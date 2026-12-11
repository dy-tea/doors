#extension GL_OES_standard_derivatives : enable
precision highp float;
uniform vec2 resolution;
uniform vec2 size;
uniform vec4 glow_color;
uniform float glow_range;
uniform float glow_power;
uniform float border_radius;

uniform vec4 gradient_colors[10];
uniform int gradient_count;
uniform float gradient_angle;
uniform vec4 gradient2_colors[10];
uniform int gradient2_count;
uniform float gradient2_angle;
uniform float gradient_lerp;

varying vec2 v_uv;

float sdRoundedBox(vec2 p, vec2 b, float r) {
  vec2 q = abs(p) - b + r;
  return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

// sample a linear gradient defined by an array of color stops at a given angle
vec4 sampleGradient(vec2 uv, vec4 colors[10], int count, float angle) {
  if (count <= 0) return vec4(0.0);
  if (count == 1) return colors[0];

  float s = sin(angle);
  float progress = uv.y * s + uv.x * (1.0 - s);
  progress = clamp(progress, 0.0, 1.0) * float(count - 1);
  int lo = int(floor(progress));
  int hi = lo + 1;
  float t = progress - float(lo);
  vec4 c0 = colors[0], c1 = colors[0];

  if (lo < 0 || lo > 8) lo = 9;
  c0 = colors[lo];

  if (hi >= count) return c0;

  if (hi < 0 || hi > 8) hi = 9;
  c1 = colors[hi];

  return mix(c0, c1, t);
}

void main() {
  vec2 px = v_uv * resolution;
  float d = sdRoundedBox(px - resolution * 0.5, size * 0.5, border_radius);
  if (d > 0.0) discard;

  vec4 col = glow_color;
  if (gradient_count >= 2) {
    vec4 g1 = sampleGradient(v_uv, gradient_colors, gradient_count, gradient_angle);
    if (gradient2_count >= 2) {
      vec4 g2 = sampleGradient(v_uv, gradient2_colors, gradient2_count, gradient2_angle);
      col = mix(g1, g2, gradient_lerp);
    } else {
      col = g1;
    }
  }

  float t = clamp(1.0 + d / max(glow_range, 0.001), 0.0, 1.0);
  float alpha = pow(t, max(glow_power, 1.0)) * col.a;
  if (alpha < 0.003) discard;
  gl_FragColor = vec4(col.rgb * alpha, alpha);
}
