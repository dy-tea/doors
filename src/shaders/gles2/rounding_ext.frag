#extension GL_OES_EGL_image_external : require
precision highp float;
uniform samplerExternalOES tex;
uniform vec4 dst_rect;
uniform vec4 uv_affine_x;
uniform vec4 uv_affine_y;
uniform vec4 solid_color;
uniform vec4 radii;
uniform vec4 extra;
varying vec2 v_uv;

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
  float t = clamp((dist - radius) / max(extra.z, 0.0001) + 0.5, 0.0, 1.0);
  return 1.0 - t * t * (3.0 - 2.0 * t);
}

void main() {
  vec2 resolution = extra.xy;
  vec2 px = v_uv * resolution;
  vec2 d0 = dst_rect.xy;
  vec2 d1 = d0 + dst_rect.zw;
  if (px.x < d0.x || px.y < d0.y || px.x >= d1.x || px.y >= d1.y)
    discard;

  vec2 f = clamp((px - d0) / dst_rect.zw, 0.0, 1.0);
  float flip_y = uv_affine_y.w;
  if (flip_y > 0.5)
    f.y = 1.0 - f.y;

  vec4 col;
  if (extra.w > 0.5) {
    col = solid_color;
  } else {
    vec2 uv = uv_affine_x.xy + f.x * uv_affine_x.zw + f.y * uv_affine_y.xy;
    col = texture2D(tex, uv);
  }
  col *= uv_affine_y.z;

  float alpha = rounding_alpha(px, resolution, radii);
  col *= alpha;
  if (col.a < 0.001)
    discard;
  gl_FragColor = col;
}
