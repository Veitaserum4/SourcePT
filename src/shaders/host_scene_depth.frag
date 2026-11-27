#version 450
// The frame's depth buffer (REMIXAPI_HOST_TARGET_FRAME_DEPTH_EXT) from the
// scene's depth as the runtime's renderer left it
// (REMIXAPI_HOST_TARGET_SCENE_DEPTH_EXT: the frame's own depth buffer, at the
// frame's size, the world camera's depth-buffer value), as the game's
// projection would have written it. The view depth host_frame_depth.frag
// takes is the tracer's, at its render resolution: under an upscaler a draw
// tested against it (an addon's water) met the scene in steps several pixels
// wide.
// The frame's projection maps a view depth z to a + b / z, so 1 / z = (d - a) / b;
// the game's device z = p22 + p32 / z. 1 (the far plane) where nothing was drawn.
// a and b are the runtime's (REMIXAPI_HOST_PASS_SCENE_DEPTH_TERMS_EXT: written
// over the pass's last two floats): the frame is not always drawn with the
// projection the proxy set up (a traced view model moves the near plane in).
layout(binding = 0) uniform sampler2D sceneDepth;
layout(push_constant) uniform Push {
  float p22, p32; // the draw's projection: third column, rows 3 and 4 (D3D row vectors)
  float a, b;     // the scene depth's terms, from the runtime
} push;
// By the pixel, not host_depth.vert's uv: the copy is the frame's size and
// lies as the frame's depth buffer does (by uv it came out upside down, the
// water tested against the sky's depth over the ground and the reverse).
void main() {
  const float depth = texelFetch(sceneDepth, ivec2(gl_FragCoord.xy), 0).r;
  gl_FragDepth = depth < 1 ? clamp(push.p22 + push.p32 * (depth - push.a) / push.b, 0, 1) : 1;
}
