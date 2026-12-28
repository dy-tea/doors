precision highp float;
uniform sampler2D tex;
uniform sampler2D mask_tex;
uniform vec4 src_rect;
varying vec2 v_uv;

void main() {
  vec4 m = texture2D(mask_tex, v_uv);
  vec4 c = texture2D(tex, src_rect.xy + v_uv * src_rect.zw);
  gl_FragColor = vec4(c.rgb * m.a, c.a * m.a);
}
