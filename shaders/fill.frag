#version 450
// The same colour into every target; the write masks choose.
layout(location = 0) in vec4 v_value;
layout(location = 0) out vec4 o_color0;
layout(location = 1) out vec4 o_color1;
layout(location = 2) out vec4 o_color2;
layout(location = 3) out vec4 o_color3;

void main()
{
	o_color0 = v_value;
	o_color1 = v_value;
	o_color2 = v_value;
	o_color3 = v_value;
}
