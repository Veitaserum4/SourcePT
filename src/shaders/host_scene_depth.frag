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
  float corner;   // 1: the depth at the pixel's upper left corner (see main)
  float unused;
  float a, b;     // the scene depth's terms, from the runtime
} push;
// By the pixel, not host_depth.vert's uv: the copy is the frame's size and
// lies as the frame's depth buffer does (by uv it came out upside down, the
// water tested against the sky's depth over the ground and the reverse).
//
// The host's draws are replayed with D3D9's pixel centres, half a pixel up and
// left of the frame's: the point of the scene a replayed pixel shows is the
// one at this pixel's upper left corner. A depth-buffer value is linear across
// the screen on a plane, so the mean of the four pixels around that corner is
// the plane's depth there. Without it a floor seen at a shallow angle was
// half a pixel nearer than what was drawn on it, more than a decal's lift a
// few steps away: an addon's paint was cut off across the floor.
void main() {
  const ivec2 pixel = ivec2(gl_FragCoord.xy);
  float depth = texelFetch(sceneDepth, pixel, 0).r;
  if (push.corner > 0.5) {
    const ivec2 other = max(pixel - 1, ivec2(0));
    depth = 0.25 * (depth + texelFetch(sceneDepth, ivec2(other.x, pixel.y), 0).r +
                    texelFetch(sceneDepth, ivec2(pixel.x, other.y), 0).r + texelFetch(sceneDepth, other, 0).r);
  }
  gl_FragDepth = depth < 1 ? clamp(push.p22 + push.p32 * (depth - push.a) / push.b, 0, 1) : 1;
}
