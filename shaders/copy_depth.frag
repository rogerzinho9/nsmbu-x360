#version 450
// Depth from a texture a resolve wrote it to.
layout(location = 0) in vec4 v_value;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_depth;

void main()
{
	gl_FragDepth = texture(u_depth, v_value.xy).x;
	o_color = vec4(0.0);
}
