#version 450
// tu_probe's triangle (src/tu_probe.c): one colour, the push constants'
layout(push_constant) uniform Draw {
	vec4 color;
	vec4 place;
} draw;

layout(location = 0) out vec4 color;

void main()
{
	color = draw.color;
}
