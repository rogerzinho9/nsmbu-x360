#version 450
// The texture into every target; the write masks choose.
layout(location = 0) in vec4 v_value;
layout(location = 0) out vec4 o_color0;
layout(location = 1) out vec4 o_color1;
layout(location = 2) out vec4 o_color2;
layout(location = 3) out vec4 o_color3;
layout(set = 0, binding = 0) uniform sampler2D u_texture;

void main()
{
	vec4 color = texture(u_texture, v_value.xy);
	o_color0 = color;
	o_color1 = color;
	o_color2 = color;
	o_color3 = color;
}
