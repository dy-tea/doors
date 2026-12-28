#version 450
layout(binding = 0) uniform sampler2D tex;
layout(binding = 1) uniform sampler2D mask_tex;
layout(push_constant) uniform PC {
  vec4 src_rect;
} pc;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 fragColor;

void main() {
  vec4 m = texture(mask_tex, v_uv);
  vec4 c = texture(tex, pc.src_rect.xy + v_uv * pc.src_rect.zw);
  fragColor = vec4(c.rgb * m.a, c.a * m.a);
}
