#version 450

layout(location = 0) out vec2 v_uv;

layout(push_constant) uniform PresentPC {
  vec4 rect_norm;
  uint apply_gamut;
  uint is_overlay;
  uint pad0;
  uint pad1;
  vec4 gamut_row0;
  vec4 gamut_row1;
  vec4 gamut_row2;
} pc;

void main() {
  const vec2 unit[4] = vec2[4](
      vec2(0.0, 0.0),
      vec2(1.0, 0.0),
      vec2(0.0, 1.0),
      vec2(1.0, 1.0)
  );
  vec2 p = mix(pc.rect_norm.xy, pc.rect_norm.zw, unit[gl_VertexIndex]);
  gl_Position = vec4(p.x * 2.0 - 1.0, p.y * 2.0 - 1.0, 0.0, 1.0);
  v_uv = unit[gl_VertexIndex];
}
