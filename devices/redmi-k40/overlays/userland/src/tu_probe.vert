#version 450
// tu_probe's triangle (src/tu_probe.c, steps 4 and 5): its corners from the vertex's index, no vertex buffer; where it
// goes and how big from the push constants (place: x, y, scale, depth)
layout(push_constant) uniform Draw {
	vec4 color;
	vec4 place;
} draw;

void main()
{
	const vec2 corner[3] = vec2[3](vec2(0.0, -0.8), vec2(0.8, 0.8), vec2(-0.8, 0.8));

	gl_Position = vec4(corner[gl_VertexIndex] * draw.place.z + draw.place.xy, draw.place.w, 1.0);
}
