// Adapted from https://github.com/antimatter15/splat
// Draws one quad per visible splat. Everything (screen position, ellipse axes, color)
// was computed by splat_project.comp; this shader only reads it in sorted order.
#version 430

in vec3 position;   // quad corner (-2 .. 2), shared by all instances

// Visible splats sorted by depth: instance i draws projected[sortedIdx[i]]
layout(std430, binding = 8) readonly buffer SortedIndices { uint sortedIdx[]; };

// Per visible splat: vec4(center.xy, axis1.xy), vec4(axis2.xy, color rg, color ba as half floats)
layout(std430, binding = 10) readonly buffer Projected { uvec4 projected[]; };

out vec4 vColor;
out vec2 vPosition;

void main () {
	uint slot = sortedIdx[gl_InstanceID];
	uvec4 p0 = projected[slot * 2u + 0u];
	uvec4 p1 = projected[slot * 2u + 1u];

	vec2 center = uintBitsToFloat(p0.xy);
	vec2 axis1  = uintBitsToFloat(p0.zw);
	vec2 axis2  = uintBitsToFloat(p1.xy);
	vec2 rg = unpackHalf2x16(p1.z);
	vec2 ba = unpackHalf2x16(p1.w);

	vColor = vec4(rg, ba);
	vPosition = position.xy;
	gl_Position = vec4(center + position.x * axis1 + position.y * axis2, 0.0, 1.0);
}
