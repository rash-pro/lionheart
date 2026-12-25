#ifndef PRIMITIVE_H
#define PRIMITIVE_H

layout(location = 0) noperspective in mediump vec4 vColor;
layout(location = 2) flat in mediump ivec3 vParam;
#ifdef TEXTURED
     #include "vram.h"
#endif
layout(location = 0) out vec4 FragColor;
layout(set = 0, binding = 2) uniform sampler2D uDitherLUT;

// A game can draw its own picture over itself again and again, a little brighter each time, and count on what the
// PS1 cuts from 15-bit colors: 8 bits would add up to a far brighter picture. Draws of that kind use the PS1's
// arithmetic, with a pixel of the target as its pixel. Colors are from 0 to 255 here.
bool cuts_colors()
{
	return (vParam.z & 0x10) != 0;
}

vec3 cut(vec3 color, float step)
{
	return floor(color / step + 0.001) * step;
}

vec3 cut_to_15_bits(vec3 color, bool blended)
{
	color = cut(color, 1.0);
	if ((vParam.z & 0x20) != 0)
		color += round(texelFetch(uDitherLUT, ivec2(gl_FragCoord.xy) & 3, 0).x * 255.0) - 4.0;
	// The blend that adds a quarter cuts it too.
	return cut(clamp(color, 0.0, 255.0), blended && (vParam.z & 0x40) != 0 ? 32.0 : 8.0);
}

vec3 shade(vec4 texel)
{
	if (!cuts_colors())
		return texel.rgb * vColor.rgb * (255.0 / 128.0);
	return cut_to_15_bits(cut(texel.rgb * 255.0, 8.0) * round(vColor.rgb * 255.0) / 128.0, texel.a > 0.5) / 255.0;
}

#endif
