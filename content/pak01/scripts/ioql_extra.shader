seeThroughShader
{
	nopicmip
	seethrough
	deformVertexes wave 100 sin 0 0 0 0
	{
		map textures/effects/quadmap2.tga
		blendfunc add
		tcGen environment
                tcmod rotate 30
                tcmod scroll 1 .1
	}
}