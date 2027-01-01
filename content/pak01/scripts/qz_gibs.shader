qzGibBright
{
	{
		map dlc_gibs/gibs.jpg
		rgbGen lightingDiffuse
	}
	{
		map $whiteimage
		blendfunc GL_DST_COLOR GL_ONE
		rgbGen entity
	}
}

qzGibDim
{
	{
		map dlc_gibs/gibs.jpg
		rgbGen lightingDiffuse
	}
	{
		map $whiteimage
		blendfunc GL_DST_COLOR GL_ZERO
		rgbGen entity
	}
}

qzGibColor
{
	{
		map dlc_gibs/gibs.jpg
		rgbGen lightingDiffuse
	}
	{
		map $whiteimage
		blendfunc GL_ONE GL_ONE
		rgbGen const ( 0.25 0.25 0.25 )
	}
	{
		map $whiteimage
		blendfunc GL_DST_COLOR GL_ZERO
		rgbGen entity
	}
}
