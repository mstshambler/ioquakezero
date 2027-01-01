/*
===========================================================================
Copyright (C) 2026 Quake Zero contributors

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/
#include "client.h"
#include "snd_local.h"
#include "../renderercommon/tr_simd.h"

#define HRTF_FILE "sound/hrtf/kemar.hrtf"
#define HRTF_MAGIC "QZROHRTF"
#define HRTF_HEADER 48
#define HRTF_MAX_TAPS 144
#define HRTF_LEAD 8
#define HRTF_HALF 16
#define HRTF_MAX_DELAY 64
#define HRTF_BLOCK 1024
#define HRTF_FADE 512
#define HRTF_RAW 16384
#define HRTF_SHIFT_HALF 4
#define HRTF_SHIFT_TAPS (HRTF_SHIFT_HALF * 2)
#define HRTF_SHIFT_PHASES 256
#define HRTF_MAX_SLIDE 0.25f
#define HRTF_SLOTS 64

cvar_t* s_hrtf;

typedef struct {
    float coef[2][HRTF_MAX_TAPS];
    float delay[2];
    float weight;
} hrtfFilter_t;

typedef struct {
    const void* key;
    int end;
    hrtfFilter_t filter;
} hrtfSlot_t;

static struct {
    qboolean loaded;
    qboolean failed;
    int speed;
    int taps;
    int numEl;
    int numAz;
    float elMin;
    float elStep;
    float azStep;
    int history;
    int lead;
    float center;
    float* coefs;
    float* delays;
} hrtf;

static float hrtfRaw[HRTF_RAW];
static float hrtfIn[HRTF_BLOCK + HRTF_MAX_TAPS + HRTF_MAX_DELAY + HRTF_SHIFT_TAPS + 1];
static float hrtfRow[2][HRTF_BLOCK + HRTF_MAX_DELAY + HRTF_SHIFT_TAPS + 1];
static float hrtfOut[2][HRTF_BLOCK];
static float hrtfJump[HRTF_BLOCK];
static float hrtfShift[HRTF_SHIFT_PHASES + 1][HRTF_SHIFT_TAPS];
static hrtfSlot_t hrtfSlots[HRTF_SLOTS];
static hrtfFilter_t hrtfFrom;
static hrtfFilter_t hrtfTo;

static int S_HrtfInt(const byte* p) {
    int v;

    CopyLittleLong(&v, p);
    return v;
}

static short S_HrtfShort(const byte* p) {
    short v;

    CopyLittleShort(&v, p);
    return v;
}

static void S_HrtfShiftTable(void) {
    int i, j, k;

    for (i = 0; i <= HRTF_SHIFT_PHASES; i++) {
        const double x = HRTF_SHIFT_HALF - 1 + i / (double)HRTF_SHIFT_PHASES;

        for (k = 0; k < HRTF_SHIFT_TAPS; k++) {
            double w = 1.0;

            for (j = 0; j < HRTF_SHIFT_TAPS; j++) {
                if (j != k) {
                    w *= (x - j) / (k - j);
                }
            }
            hrtfShift[i][k] = (float)w;
        }
    }
}

static qboolean S_HrtfLoad(void) {
    byte* buf;
    int len, version, rate, taps, numEl, numAz, elMin, elStep, azStep, frac, cells, outTaps, lead, i, j, k;
    float scale, ratio, maxDelay, minDelay;
    float* kernels;
    const byte* delays;
    const byte* coefs;

    len = FS_ReadFile(HRTF_FILE, (void**)&buf);
    if (!buf) {
        return qfalse;
    }
    if (len < HRTF_HEADER || memcmp(buf, HRTF_MAGIC, 8)) {
        FS_FreeFile(buf);
        return qfalse;
    }

    version = S_HrtfInt(buf + 8);
    rate = S_HrtfInt(buf + 12);
    taps = S_HrtfInt(buf + 16);
    numEl = S_HrtfInt(buf + 20);
    numAz = S_HrtfInt(buf + 24);
    elMin = S_HrtfInt(buf + 28);
    elStep = S_HrtfInt(buf + 32);
    azStep = S_HrtfInt(buf + 36);
    frac = S_HrtfInt(buf + 40);
    CopyLittleLong(&scale, buf + 44);

    if (version != 1 || rate < 8000 || rate > 192000 || taps < 1 || taps > HRTF_MAX_TAPS || numEl < 2 || numEl > 64 ||
        numAz < 2 || numAz > 720 || elStep <= 0 || azStep <= 0 || numAz * azStep != 360 || frac <= 0) {
        FS_FreeFile(buf);
        return qfalse;
    }

    cells = numEl * numAz * 2;
    if (len != HRTF_HEADER + cells * 2 + cells * taps * 2) {
        FS_FreeFile(buf);
        return qfalse;
    }

    ratio = (float)dma.speed / rate;
    lead = dma.speed == rate ? 0 : (int)(HRTF_LEAD * ratio);
    outTaps = (int)ceil(taps * ratio) + lead;
    if (outTaps < 1 || outTaps > HRTF_MAX_TAPS) {
        FS_FreeFile(buf);
        return qfalse;
    }

    delays = buf + HRTF_HEADER;
    coefs = delays + cells * 2;

    hrtf.coefs = Z_Malloc(cells * outTaps * sizeof(float));
    hrtf.delays = Z_Malloc(cells * sizeof(float));

    kernels = Z_Malloc(outTaps * HRTF_HALF * 2 * sizeof(float));
    for (k = 0; k < outTaps; k++) {
        double x = (k - lead) / (double)ratio;

        S_ResampleKernel(kernels + k * HRTF_HALF * 2, HRTF_HALF, x - floor(x), 1.0);
    }

    maxDelay = 0.0f;
    minDelay = HRTF_MAX_DELAY;
    for (i = 0; i < cells; i++) {
        const byte* in = coefs + i * taps * 2;
        float* out = hrtf.coefs + i * outTaps;

        hrtf.delays[i] = S_HrtfShort(delays + i * 2) * ratio / frac;
        if (hrtf.delays[i] < 0.0f) {
            hrtf.delays[i] = 0.0f;
        }
        minDelay = MIN(minDelay, hrtf.delays[i]);
        if (hrtf.delays[i] > maxDelay) {
            maxDelay = hrtf.delays[i];
        }

        for (k = 0; k < outTaps; k++) {
            double x = (k - lead) / (double)ratio;
            int i0 = (int)floor(x);
            float sum = 0.0f;

            if (!lead) {
                out[k] = S_HrtfShort(in + k * 2) * scale;
                continue;
            }
            for (j = 0; j < HRTF_HALF * 2; j++) {
                const int at = i0 + j - (HRTF_HALF - 1);

                if (at >= 0 && at < taps) {
                    sum += kernels[k * HRTF_HALF * 2 + j] * S_HrtfShort(in + at * 2);
                }
            }
            out[k] = sum * scale / ratio;
        }
    }
    Z_Free(kernels);
    for (i = 0; i < cells; i++) {
        hrtf.delays[i] -= minDelay;
    }
    maxDelay -= minDelay;
    FS_FreeFile(buf);

    if (maxDelay + 1.0f > HRTF_MAX_DELAY) {
        S_HrtfShutdown();
        return qfalse;
    }

    hrtf.speed = dma.speed;
    hrtf.taps = outTaps;
    hrtf.numEl = numEl;
    hrtf.numAz = numAz;
    hrtf.elMin = elMin;
    hrtf.elStep = elStep;
    hrtf.azStep = azStep;
    hrtf.history = (int)ceil(maxDelay) + 1 + outTaps + HRTF_SHIFT_HALF;
    hrtf.lead = lead;
    i = (int)Com_Clamp(0, numEl - 1, -elMin / elStep) * numAz * 2;
    hrtf.center = floorf((hrtf.delays[i] + hrtf.delays[i + 1]) * 0.5f + 0.5f);
    S_HrtfShiftTable();
    hrtf.loaded = qtrue;

    Com_DPrintf("HRTF: %s, %d taps at %d Hz\n", HRTF_FILE, outTaps, dma.speed);
    return qtrue;
}

void S_HrtfShutdown(void) {
    if (hrtf.coefs) {
        Z_Free(hrtf.coefs);
    }
    if (hrtf.delays) {
        Z_Free(hrtf.delays);
    }
    Com_Memset(&hrtf, 0, sizeof(hrtf));
    Com_Memset(hrtfSlots, 0, sizeof(hrtfSlots));
}

qboolean S_HrtfActive(void) {
    if (!s_hrtf || !s_hrtf->integer || dma.channels != 2) {
        return qfalse;
    }
    if (hrtf.loaded && hrtf.speed != dma.speed) {
        S_HrtfShutdown();
    }
    if (!hrtf.loaded && !hrtf.failed) {
        if (!S_HrtfLoad()) {
            hrtf.failed = qtrue;
            Com_Printf(S_COLOR_YELLOW "WARNING: could not load %s; 3D sound is disabled\n", HRTF_FILE);
        }
    }
    return hrtf.loaded;
}

static void S_HrtfClear(hrtfFilter_t* f) {
    Com_Memset(f, 0, sizeof(*f));
}

static void S_HrtfAdd(const vec3_t dir, float gain, hrtfFilter_t* f) {
    const float weight = gain * gain;
    int idx[4], e0, a0, a1, ear, k, j, taps;
    float w[4], az, el, fe, fa, te, ta;

    taps = hrtf.taps;
    f->weight += weight;
    if (VectorCompare(dir, vec3_origin)) {
        for (ear = 0; ear < 2; ear++) {
            f->coef[ear][taps - 1 - hrtf.lead] += gain * 0.5f;
            f->delay[ear] += hrtf.center * weight;
        }
        return;
    }

    az = RAD2DEG(atan2(-dir[1], dir[0]));
    if (az < 0.0f) {
        az += 360.0f;
    }
    el = RAD2DEG(atan2(dir[2], sqrt(dir[0] * dir[0] + dir[1] * dir[1])));

    fe = (el - hrtf.elMin) / hrtf.elStep;
    if (fe < 0.0f) {
        fe = 0.0f;
    } else if (fe > hrtf.numEl - 1) {
        fe = hrtf.numEl - 1;
    }
    e0 = (int)fe;
    if (e0 < 0) {
        e0 = 0;
    } else if (e0 > hrtf.numEl - 2) {
        e0 = hrtf.numEl - 2;
    }
    te = fe - e0;

    fa = az / hrtf.azStep;
    a0 = (int)fa;
    ta = fa - a0;
    a0 %= hrtf.numAz;
    if (a0 < 0) {
        a0 += hrtf.numAz;
    }
    a1 = (a0 + 1) % hrtf.numAz;

    idx[0] = e0 * hrtf.numAz + a0;
    idx[1] = e0 * hrtf.numAz + a1;
    idx[2] = (e0 + 1) * hrtf.numAz + a0;
    idx[3] = (e0 + 1) * hrtf.numAz + a1;
    w[0] = (1.0f - te) * (1.0f - ta);
    w[1] = (1.0f - te) * ta;
    w[2] = te * (1.0f - ta);
    w[3] = te * ta;

    for (ear = 0; ear < 2; ear++) {
        float delay = 0.0f;

        for (j = 0; j < 4; j++) {
            const float* src = hrtf.coefs + (idx[j] * 2 + ear) * taps;
            const float wg = w[j] * gain;

            delay += hrtf.delays[idx[j] * 2 + ear] * w[j];
            for (k = 0; k < taps; k++) {
                f->coef[ear][taps - 1 - k] += wg * src[k];
            }
        }
        f->delay[ear] += delay * weight;
    }
}

void S_Convolve(const float* coef, int taps, const float* x, int n, float* out) {
    int i = 0, k;

#ifdef USE_SIMD
    for (; i + 32 <= n; i += 32) {
        simd4f_t s0, s1, s2, s3, s4, s5, s6, s7;

        s0 = s1 = s2 = s3 = s4 = s5 = s6 = s7 = S4_Set1(0.0f);
        for (k = 0; k < taps; k++) {
            const simd4f_t c = S4_Set1(coef[k]);
            const float* xk = x + i + k;

            s0 = S4_Add(s0, S4_Mul(c, S4_Load(xk)));
            s1 = S4_Add(s1, S4_Mul(c, S4_Load(xk + 4)));
            s2 = S4_Add(s2, S4_Mul(c, S4_Load(xk + 8)));
            s3 = S4_Add(s3, S4_Mul(c, S4_Load(xk + 12)));
            s4 = S4_Add(s4, S4_Mul(c, S4_Load(xk + 16)));
            s5 = S4_Add(s5, S4_Mul(c, S4_Load(xk + 20)));
            s6 = S4_Add(s6, S4_Mul(c, S4_Load(xk + 24)));
            s7 = S4_Add(s7, S4_Mul(c, S4_Load(xk + 28)));
        }
        S4_Store(out + i, s0);
        S4_Store(out + i + 4, s1);
        S4_Store(out + i + 8, s2);
        S4_Store(out + i + 12, s3);
        S4_Store(out + i + 16, s4);
        S4_Store(out + i + 20, s5);
        S4_Store(out + i + 24, s6);
        S4_Store(out + i + 28, s7);
    }
    for (; i + 4 <= n; i += 4) {
        simd4f_t s = S4_Set1(0.0f);

        for (k = 0; k < taps; k++) {
            s = S4_Add(s, S4_Mul(S4_Set1(coef[k]), S4_Load(x + i + k)));
        }
        S4_Store(out + i, s);
    }
#endif
    for (; i < n; i++) {
        float s = 0.0f;

        for (k = 0; k < taps; k++) {
            s += coef[k] * x[i + k];
        }
        out[i] = s;
    }
}

static float S_HrtfDot(const float* c, const float* x) {
    float sum = 0.0f;
    int k;

    for (k = 0; k < HRTF_SHIFT_TAPS; k++) {
        sum += c[k] * x[k];
    }
    return sum;
}

static void S_HrtfGlide(const float* x, float pos, float step, int n, float* out) {
    int i = 0;

#ifdef USE_SIMD
    for (; i + 4 <= n; i += 4) {
        simd4f_t s[4];
        int k;

        for (k = 0; k < 4; k++) {
            const float p = pos + step * (i + k);
            const int at = (int)p;
            const float* c = hrtfShift[(int)((p - at) * HRTF_SHIFT_PHASES + 0.5f)];

            s[k] = S4_Add(S4_Mul(S4_Load(c), S4_Load(x + at)), S4_Mul(S4_Load(c + 4), S4_Load(x + at + 4)));
        }
        S4_Transpose(s[0], s[1], s[2], s[3]);
        S4_Store(out + i, S4_Add(S4_Add(s[0], s[1]), S4_Add(s[2], s[3])));
    }
#endif
    for (; i < n; i++) {
        const float p = pos + step * i;
        const int at = (int)p;

        out[i] = S_HrtfDot(hrtfShift[(int)((p - at) * HRTF_SHIFT_PHASES + 0.5f)], x + at);
    }
}

static void S_HrtfShift(const float* x, float pos, int n, float* out) {
    const int at = (int)pos;
    const int phase = (int)((pos - at) * HRTF_SHIFT_PHASES + 0.5f);

    if (phase == 0) {
        Com_Memcpy(out, x + at + HRTF_SHIFT_HALF - 1, n * sizeof(float));
    } else {
        S_Convolve(hrtfShift[phase], HRTF_SHIFT_TAPS, x + at, n, out);
    }
}

static void S_HrtfEar(const hrtfFilter_t* from, const hrtfFilter_t* to, int ear, int done, int n, int fade, float* out) {
    const float end = to->delay[ear];
    const float begin = done < fade ? from->delay[ear] : end;
    const int first = -(int)MAX(begin, end) - HRTF_SHIFT_HALF;
    const int count = n - (int)MIN(begin, end) + HRTF_SHIFT_HALF - first;
    const float* x = hrtfIn + hrtf.history + first - (hrtf.taps - 1);
    const float start = -first - (HRTF_SHIFT_HALF - 1);
    int glide = 0;

    S_Convolve(to->coef[ear], hrtf.taps, x, count, hrtfRow[1]);
    if (done < fade && fabsf(end - begin) > fade * HRTF_MAX_SLIDE) {
        int i;

        S_Convolve(from->coef[ear], hrtf.taps, x, count, hrtfRow[0]);
        glide = MIN(n, fade - done);
        S_HrtfShift(hrtfRow[0], start - begin, glide, hrtfJump);
        S_HrtfShift(hrtfRow[1], start - end, glide, out);
        for (i = 0; i < glide; i++) {
            out[i] = hrtfJump[i] + (out[i] - hrtfJump[i]) * ((done + i + 1) / (float)fade);
        }
    } else if (done < fade) {
        const float slide = (end - begin) / fade;
        const float pos = start - begin - slide * (done + 1);
        const float rate = 1.0f / (fade * (1.0f - slide));
        const float t = (done + 1) / (float)fade - (pos + HRTF_SHIFT_HALF - 1) * rate;
        int i;

        S_Convolve(from->coef[ear], hrtf.taps, x, count, hrtfRow[0]);
        for (i = 0; i < count; i++) {
            hrtfRow[0][i] += (hrtfRow[1][i] - hrtfRow[0][i]) * (t + rate * i);
        }
        glide = MIN(n, fade - done);
        if (begin == end) {
            S_HrtfShift(hrtfRow[0], pos, glide, out);
        } else {
            S_HrtfGlide(hrtfRow[0], pos, 1.0f - slide, glide, out);
        }
    }
    if (glide < n) {
        S_HrtfShift(hrtfRow[1], start + glide - end, n - glide, out + glide);
    }
}

static void S_HrtfFinish(hrtfFilter_t* f) {
    const float scale = f->weight > 0.0f ? 1.0f / f->weight : 0.0f;

    f->delay[0] *= scale;
    f->delay[1] *= scale;
}

static hrtfSlot_t* S_HrtfSlot(const void* key) {
    hrtfSlot_t* oldest = hrtfSlots;
    int i;

    for (i = 0; i < HRTF_SLOTS; i++) {
        hrtfSlot_t* slot = &hrtfSlots[i];

        if (slot->key == key) {
            return slot;
        }
        if (slot->end < oldest->end) {
            oldest = slot;
        }
    }
    oldest->key = key;
    oldest->end = -1;
    return oldest;
}

static const hrtfFilter_t* S_HrtfLoop(const channel_t* ch, float g, hrtfSlot_t* slot) {
    int i;

    for (i = 0; i <= ch->hrtfMore; i++) {
        S_HrtfAdd(ch[i].hrtfDir, ch[i].hrtfGain * g, &hrtfTo);
    }
    S_HrtfFinish(&hrtfTo);
    return slot->end == s_paintedtime && memcmp(&slot->filter, &hrtfTo, sizeof(hrtfTo)) ? &slot->filter : NULL;
}

static const hrtfFilter_t* S_HrtfShot(const channel_t* ch, float g) {
    hrtfState_t* st = ch->hrtf;
    const qboolean moved = (qboolean)(st->id == ch->id && (!VectorCompare(ch->hrtfDir, st->dir) || ch->hrtfGain != st->gain));

    S_HrtfAdd(ch->hrtfDir, ch->hrtfGain * g, &hrtfTo);
    S_HrtfFinish(&hrtfTo);
    if (moved) {
        S_HrtfClear(&hrtfFrom);
        S_HrtfAdd(st->dir, st->gain * g, &hrtfFrom);
        S_HrtfFinish(&hrtfFrom);
    }
    VectorCopy(ch->hrtfDir, st->dir);
    st->gain = ch->hrtfGain;
    st->id = ch->id;
    return moved ? &hrtfFrom : NULL;
}

qboolean S_HrtfPaint(const channel_t* ch, const sfx_t* sc, int count, double base, paintSample_t* samp, float vol, qboolean loop) {
    const hrtfFilter_t* last;
    hrtfSlot_t* slot = NULL;
    float scale;
    int done, n, fade, i, history;

    if (!ch->hrtf || !hrtf.loaded || hrtf.speed != dma.speed || sc->soundChannels <= 0 || sc->soundLength <= 0) {
        return qfalse;
    }

    history = hrtf.history;
    scale = (ch->doppler && ch->dopplerScale != 1.0f) ? ch->dopplerScale : 1.0f;
    if (scale != 1.0f && (int)((HRTF_RAW - 2) / scale) - history - HRTF_SHIFT_HALF < 1) {
        return qfalse;
    }

    S_HrtfClear(&hrtfTo);
    if (loop) {
        slot = S_HrtfSlot(ch->doppler ? (const void*)ch->hrtf : (const void*)sc);
        last = S_HrtfLoop(ch, vol / 256.0f, slot);
    } else {
        last = S_HrtfShot(ch, vol / 256.0f);
    }
    fade = last ? MIN(count, HRTF_FADE) : 0;

    for (done = 0; done < count; done += n) {
        n = count - done;
        if (n > HRTF_BLOCK) {
            n = HRTF_BLOCK;
        }

        if (scale == 1.0f) {
            S_FetchSound(sc, loop, (int)base + done - history, history + n + HRTF_SHIFT_HALF, -1, hrtfIn);
        } else {
            int from, to;
            const int limit = (int)((HRTF_RAW - 2) / scale) - history - HRTF_SHIFT_HALF;

            if (n > limit) {
                n = limit;
            }
            from = (int)floor(base + (done - history) * scale);
            to = (int)floor(base + (done + n + HRTF_SHIFT_HALF) * scale) + 1;
            S_FetchSound(sc, loop, from, to - from, -1, hrtfRaw);
            for (i = 0; i < history + n + HRTF_SHIFT_HALF; i++) {
                int a = (int)floor(base + (done - history + i) * scale) - from;
                int b = (int)floor(base + (done - history + i + 1) * scale) - from;
                float sum = 0.0f;
                int j;

                if (b <= a) {
                    b = a + 1;
                }
                for (j = a; j < b; j++) {
                    sum += hrtfRaw[j];
                }
                hrtfIn[i] = sum / (b - a);
            }
        }

        S_HrtfEar(last, &hrtfTo, 0, done, n, fade, hrtfOut[0]);
        S_HrtfEar(last, &hrtfTo, 1, done, n, fade, hrtfOut[1]);

        for (i = 0; i < n; i++) {
            samp[done + i].left += hrtfOut[0][i];
            samp[done + i].right += hrtfOut[1][i];
        }
    }
    if (slot) {
        slot->filter = hrtfTo;
        slot->end = s_paintedtime + count;
    }
    return qtrue;
}
