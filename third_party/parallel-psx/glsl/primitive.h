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

// That cut takes half a step on average from light that is added or taken away, and everything from fainter light:
// many faint draws over each other would add up to a visible patch. These draws lose the mean instead, which gives the
// PS1's brightness without its steps.
vec3 lose_half_a_step(vec3 color)
{
	if ((vParam.z & 0x80) == 0)
		return color;
	vec3 light = clamp(color, 0.0, 1.0) * 255.0;
	vec3 whole = vec3(0.0);
	if ((vParam.z & 0x20) == 0) {
		// Without dithering, a texel of 5 bits times a tint like 0x40 or 0x80 has fewer bits to lose, or none.
		ivec3 tint = ivec3(round(vColor.rgb * 255.0));
		whole = clamp(vec3(tint & -tint) / 16.0, 1.0, 8.0);
	}
	// A quarter is cut again after it is taken: steps of 32. The first is steeper here, as smoke is mostly faint.
	if ((vParam.z & 0x40) != 0)
		light = min(light - 0.5 * (32.0 - whole), 2.0 * (light - 24.0));
	else // A full color stays full, so that a fade to black ends in black.
		light = mix(light - 0.5 * (8.0 - whole), light, greaterThan(light, vec3(251.5)));
	return max(light, 0.0) / 255.0;
}

vec3 shade(vec4 texel)
{
	if (cuts_colors())
		return cut_to_15_bits(cut(texel.rgb * 255.0, 8.0) * round(vColor.rgb * 255.0) / 128.0, texel.a > 0.5) / 255.0;
	vec3 color = texel.rgb * vColor.rgb * (255.0 / 128.0);
	return texel.a > 0.5 ? lose_half_a_step(color) : color;
}

vec3 shade_flat()
{
	// A GPU may pass vColor in 16-bit floats, up to 0.062 of 255 too low: 0x50 would lose a whole step.
	return cuts_colors() ? cut_to_15_bits(vColor.rgb * 255.0 + 0.0625, true) / 255.0 : lose_half_a_step(vColor.rgb);
}

#endif
