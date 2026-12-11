#version 450
layout(binding = 0) uniform sampler2D _dummy;
layout(binding = 1) uniform GradientData {
  vec4 gradient_colors[10];
  vec4 gradient2_colors[10];
  int gradient_count;
  int gradient2_count;
  float gradient_angle;
  float gradient2_angle;
  float gradient_lerp;
} gd;
layout(push_constant) uniform PC {
  vec2 resolution;
  vec2 size;
  vec4 glow_color;
  float glow_range;
  float glow_power;
  float border_radius;
  float _pad;
} pc;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 fragColor;

float sdRoundedBox(vec2 p, vec2 b, float r) {
  vec2 q = abs(p) - b + r;
  return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

vec4 sampleGradient(vec2 uv, vec4 colors[10], int count, float angle) {
  if (count <= 0) return vec4(0.0);
  if (count == 1) return colors[0];
  float s = sin(angle);
  float progress = uv.y * s + uv.x * (1.0 - s);
  progress = clamp(progress, 0.0, 1.0) * float(count - 1);
  int lo = int(floor(progress));
  int hi = lo + 1;
  float t = progress - float(lo);
  if (lo < 0 || lo > 8) lo = 9;
  vec4 c0 = colors[lo];
  if (hi >= count) return c0;
  if (hi < 0 || hi > 8) hi = 9;
  vec4 c1 = colors[hi];
  return mix(c0, c1, t);
}

void main() {
  vec2 px = v_uv * pc.resolution;
  float d = sdRoundedBox(px - pc.resolution * 0.5, pc.size * 0.5, pc.border_radius);
  if (d > 0.0) discard;

  vec4 col = pc.glow_color;
  if (gd.gradient_count >= 2) {
    vec4 g1 = sampleGradient(v_uv, gd.gradient_colors, gd.gradient_count, gd.gradient_angle);
    if (gd.gradient2_count >= 2) {
      vec4 g2 = sampleGradient(v_uv, gd.gradient2_colors, gd.gradient2_count, gd.gradient2_angle);
      col = mix(g1, g2, gd.gradient_lerp);
    } else {
      col = g1;
    }
  }

  float t = clamp(1.0 + d / max(pc.glow_range, 0.001), 0.0, 1.0);
  float alpha = pow(t, max(pc.glow_power, 1.0)) * col.a;
  if (alpha < 0.003) discard;
  fragColor = vec4(col.rgb * alpha, alpha);
}
