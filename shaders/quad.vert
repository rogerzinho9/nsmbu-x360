#version 450
// A corner of a rectangle over the target, and what the pixel shader does with: a colour, or a place in the texture.
layout(location = 0) in vec3 a_position;
layout(location = 1) in vec4 a_value;
layout(location = 0) out vec4 v_value;

void main()
{
	gl_Position = vec4(a_position, 1.0);
	v_value = a_value;
}
