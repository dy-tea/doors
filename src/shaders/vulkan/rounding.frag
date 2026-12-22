#version 450
layout(binding = 0) uniform sampler2D tex;
layout(push_constant) uniform PC {
  vec4 dst_rect;
  vec4 uv_affine_x;
  vec4 uv_affine_y;
  vec4 solid_color;
  vec4 radii;
  vec4 extra;
} pc;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 fragColor;

float rounding_alpha(vec2 coords, vec2 size, vec4 r) {
  if (coords.x < 0.0 || coords.y < 0.0 || coords.x > size.x || coords.y > size.y)
    return 0.0;

  float radius = 0.0;
  vec2 center = vec2(0.0);
  bool in_corner = false;

  if (coords.x < r.x && coords.y < r.x) {
    radius = r.x;
    center = vec2(r.x, r.x);
    in_corner = true;
  } else if (coords.x > size.x - r.y && coords.y < r.y) {
    radius = r.y;
    center = vec2(size.x - r.y, r.y);
    in_corner = true;
  } else if (coords.x > size.x - r.z && coords.y > size.y - r.z) {
    radius = r.z;
    center = vec2(size.x - r.z, size.y - r.z);
    in_corner = true;
  } else if (coords.x < r.w && coords.y > size.y - r.w) {
    radius = r.w;
    center = vec2(r.w, size.y - r.w);
    in_corner = true;
  }

  if (!in_corner || radius <= 0.0)
    return 1.0;

  float dist = distance(coords, center);
  float t = clamp((dist - radius) / max(pc.extra.z, 0.0001) + 0.5, 0.0, 1.0);
  return 1.0 - t * t * (3.0 - 2.0 * t);
}

void main() {
  vec2 resolution = pc.extra.xy;
  vec2 px = v_uv * resolution;
  vec2 d0 = pc.dst_rect.xy;
  vec2 d1 = d0 + pc.dst_rect.zw;
  if (px.x < d0.x || px.y < d0.y || px.x >= d1.x || px.y >= d1.y)
    discard;

  vec2 f = clamp((px - d0) / pc.dst_rect.zw, 0.0, 1.0);
  float flip_y = pc.uv_affine_y.w;
  if (flip_y > 0.5)
    f.y = 1.0 - f.y;

  vec4 col;
  if (pc.extra.w > 0.5) {
    col = pc.solid_color;
  } else {
    vec2 uv = pc.uv_affine_x.xy + f.x * pc.uv_affine_x.zw + f.y * pc.uv_affine_y.xy;
    col = texture(tex, uv);
  }
  col *= pc.uv_affine_y.z;

  float alpha = rounding_alpha(px, resolution, pc.radii);
  col *= alpha;
  if (col.a < 0.001)
    discard;
  fragColor = col;
}
