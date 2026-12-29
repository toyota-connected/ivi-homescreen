/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <GLES2/gl2.h>

#include <array>
#include <cstddef>
#include <functional>
#include <vector>

#include "view/compositor_surface_interface.h"
#include "view/display_rotation.h"
#include "view/layer_geometry.h"

#include "gl_caps.h"

/**
 * @brief Composites a backing store onto the default framebuffer.
 *
 * Two paths, chosen per @c GlCaps:
 *   - ES3 / NV_framebuffer_blit / ANGLE_framebuffer_blit: uses
 *     @c glBlitFramebuffer.
 *   - Pure ES2: draws a textured triangle strip using a cached shader
 *     program and VBO. Linear filtering is used; no blending.
 *
 * Lazily initializes its shader resources the first time the quad path
 * is needed; releases them in the destructor. Must be destroyed with the
 * EGL context still current.
 */
class GlCompositor {
 public:
  /**
   * @brief A rounded rect to cut a quad's corners to.
   *
   * @c pos maps the quad's (s, t) to the space @c rect is in, pixels with a
   * top-left origin, the way a UvAffine maps it to texture coordinates. The
   * pixels outside the rounded rect's corners are cut away; the quad's own
   * crop is expected to have dealt with its straight edges.
   */
  // An edge distance far enough that the edge leaves the pixel whole, and
  // inside mediump's range.
  static constexpr float kNoEdge = 1.0e4f;

  struct QuadMask {
    UvAffine pos{};
    RoundedRect rect{};
    // Where the quad is drawn as pieces, each a rect of its (s, t) and whether
    // the mask is worked out there: a box around a corner, or near a clip
    // drawn as a shape (ClipPieces). The pieces go in one draw, and outside
    // them the mask is not worked out. With none, it is worked out over the
    // whole quad.
    struct Part {
      float s0{0};
      float t0{0};
      float s1{0};
      float t1{0};
      bool corner{false};
    };
    std::vector<Part> parts;
    // Or the quad as two triangles given outright: each vertex in the
    // viewport's NDC, at (s, t) of the quad, with m 1 where the mask is worked
    // out, w its homogeneous w (1 without a perspective) and edge its distance
    // in pixels to each of the quad's edges (s = 0, s = 1, t = 0, t = 1),
    // above 0 inside, or kNoEdge for an edge left hard. For a quad that is
    // not its viewport's rect (a transformed view). Takes precedence over
    // parts.
    struct Vertex {
      float x{0};
      float y{0};
      float s{0};
      float t{0};
      float m{0};
      float w{1};
      std::array<float, 4> edge{kNoEdge, kNoEdge, kNoEdge, kNoEdge};
    };
    // Two triangles for a whole quad, or more for one drawn in pieces.
    std::vector<Vertex> verts;
    // Where (s, t) is held when sampled: s0, t0, s1, t1 (SampleClamp).
    std::array<float, 4> st_clamp{0, 0, 1, 1};
    // Clips drawn as shapes, in the same space as rect; none by default.
    ClipShapes shapes{};

    // Back to none of the above, keeping the vectors' storage.
    void Reset() {
      pos = {};
      rect = {};
      parts.clear();
      verts.clear();
      st_clamp = {0, 0, 1, 1};
      shapes = {};
    }
  };

  explicit GlCompositor(const GlCaps* caps);
  ~GlCompositor();

  GlCompositor(const GlCompositor&) = delete;
  GlCompositor& operator=(const GlCompositor&) = delete;

  /**
   * @brief Composite the given backing store into @p dst_fbo.
   *
   * @param dst_fbo         Destination framebuffer; 0 selects the default
   *                        framebuffer.
   * @param src_fbo         Source framebuffer containing @p src_color_tex.
   *                        Used by the blit path. Pass 0 to force the quad
   *                        path (e.g. raw platform-view textures with no
   *                        associated FBO).
   * @param src_color_tex   Source color texture. Used by the quad path.
   * @param src_w,src_h     Source dimensions in pixels.
   * @param dst_x,dst_y     Destination origin in @p dst_fbo, in OpenGL
   *                        coordinates (origin bottom-left).
   * @param dst_w,dst_h     Destination dimensions in pixels.
   * @param blend           When true, force the quad path with premultiplied
   *                        alpha blending so transparent pixels preserve the
   *                        underlying framebuffer content. Required for
   *                        overlay layers stacked on top of other layers.
   * @param flip_y          When true, flip the source vertically. Use for
   *                        textures drawn in GL-native (bottom-left) origin
   *                        that need to land in Flutter's top-down layout.
   */
  void CompositeToFbo(GLuint dst_fbo,
                      GLuint src_fbo,
                      GLuint src_color_tex,
                      GLsizei src_w,
                      GLsizei src_h,
                      GLint dst_x,
                      GLint dst_y,
                      GLsizei dst_w,
                      GLsizei dst_h,
                      bool blend = false,
                      bool flip_y = false,
                      bool external = false);

  /**
   * @brief Draw a platform-view layer: @p tex sampled through @p uv into the
   *        destination rect of @p dst_fbo.
   *
   * @p uv maps the destination rect to texture coordinates (see UvAffine: its
   * t axis runs top to bottom, and v = 0 is the texture's first row), which is
   * how a source crop and a buffer transform reach the draw. Always the quad
   * path: a blit can neither crop through a transform nor sample an external
   * image.
   *
   * @param dst_x,dst_y  Destination origin, OpenGL coordinates (bottom-left).
   * @param opaque       Draw alpha as 1, for an XRGB-style buffer whose alpha
   *                     channel is undefined, and a layer known to cover its
   *                     rect. Blending still follows @p blend.
   * @param alpha        The view's opacity, in [0, 1]: scales the layer's
   *                     premultiplied color.
   * @param mask         A rounded rect to cut the layer's corners to, or null.
   */
  void CompositeLayerToFbo(GLuint dst_fbo,
                           GLuint tex,
                           bool external,
                           const UvAffine& uv,
                           GLint dst_x,
                           GLint dst_y,
                           GLsizei dst_w,
                           GLsizei dst_h,
                           bool blend,
                           bool opaque,
                           float alpha = 1.0f,
                           const QuadMask* mask = nullptr);

  /**
   * @brief Draw every layer of @p surface, bottom to top, into its view rect.
   *
   * @param view        The view's rect on the target, in pixels with a
   *                    top-left origin (the FlutterLayer's offset and size).
   * @param fb_height   The target's height. Unused for a top-first target.
   * @param target_top_first  The target is scanned out first row first, so
   *                    GL's y = 0 is its top (an FBO fed to a KMS plane).
   *                    False for a window's default framebuffer, where GL's
   *                    bottom-left origin is the bottom.
   * @param blend_first Whether the first layer drawn blends (something is
   *                    already under it). Later layers blend unless opaque.
   * @param on_drawn    Called for each layer drawn, e.g. to queue its release.
   * @param layer0      Layer 0's texture, when the caller already took it this
   *                    present: drawn as is rather than imported again. A
   *                    second import replaces a frame nothing has drawn, and
   *                    no release is queued for that frame.
   * @param rotation    The target is a display turned on the GPU: @p view is
   *                    in its render space, and each layer is drawn turned
   *                    onto the panel. @p fb_height is then the panel's.
   *                    Null draws as is. Bottom-left targets only.
   * @param clip        The view's clip, in the same space as @p view: each
   *                    layer is cropped to it. Null clips to the view only.
   * @param alpha       The view's opacity, in [0, 1]. Below 1 every layer is
   *                    drawn at it, and one that covers its rect blends rather
   *                    than overwrites. Applied per layer: where two of a
   *                    view's layers overlap, the lower one shows through,
   *                    which a group opacity would not do.
   * @param rounded     The view's rounded clip, in the same space as @p view:
   *                    each layer's corners outside it are cut away, and a
   *                    layer that covers its rect blends rather than
   *                    overwrites. Null leaves corners square.
   * @param map         The view reaches the output through a rotation, skew,
   *                    mirror or perspective: its own pixels, [0, @p view.w) x
   *                    [0, @p view.h), go to the same space as @p view through
   *                    this, and each layer is drawn as the quad it makes
   *                    there, clipped to @p clip. Null draws each layer as a
   *                    rect in @p view.
   * @param shapes      The view's clips that are not rects on screen, or are
   *                    one of several rounded clips (ClipShapesOf), in the
   *                    same space as @p view: each pixel is drawn with the
   *                    share of it they let through, and @p rounded is not
   *                    drawn. Where the programs cannot take that many, they
   *                    are left out and @p rounded is drawn as before.
   * @return            The number of layers drawn.
   *
   * Imports each layer's latest frame (GetLayerGlTexture), so it runs on the
   * raster thread with the context current, like any texture composite.
   */
  size_t CompositeSurfaceLayers(
      GLuint dst_fbo,
      const ICompositorSurface& surface,
      const RectI& view,
      GLint fb_height,
      bool target_top_first,
      bool blend_first,
      const std::function<void(const ICompositorSurface::GlLayerTexture&)>&
          on_drawn = nullptr,
      const ICompositorSurface::GlLayerTexture* layer0 = nullptr,
      const DisplayRotation* rotation = nullptr,
      const RectI* clip = nullptr,
      float alpha = 1.0f,
      const RoundedRect* rounded = nullptr,
      const ViewMap* map = nullptr,
      const ClipShapes* shapes = nullptr);

  /**
   * @brief Whether CompositeToFbo may take the glBlitFramebuffer path.
   *
   * Blit cannot blend, cannot read a layer with no FBO behind it, and is a
   * resolve only: ES3 makes a blit into a multisampled draw framebuffer
   * GL_INVALID_OPERATION. Framebuffer 0 carries samples whenever the EGL
   * config has them, so that case takes the quad path instead. Static so it is
   * testable without a GL context.
   */
  static bool CanBlit(const GlCaps& caps,
                      bool external,
                      bool blend,
                      GLuint src_fbo,
                      GLuint dst_fbo) {
    if (external || blend || src_fbo == 0) {
      return false;
    }
    if (!caps.has_blit_framebuffer || caps.blit_framebuffer == nullptr) {
      return false;
    }
    return dst_fbo != 0 || caps.default_fb_samples <= 1;
  }

  // Thin wrapper: composite into the default framebuffer (FBO 0).
  void CompositeToDefault(GLuint src_fbo,
                          GLuint src_color_tex,
                          GLsizei src_w,
                          GLsizei src_h,
                          GLint dst_x,
                          GLint dst_y,
                          GLsizei dst_w,
                          GLsizei dst_h,
                          bool blend = false,
                          bool flip_y = false,
                          bool external = false) {
    CompositeToFbo(0, src_fbo, src_color_tex, src_w, src_h, dst_x, dst_y, dst_w,
                   dst_h, blend, flip_y, external);
  }

  /**
   * @brief Mark the start/end of a sequence of composite calls.
   *
   * Between BeginFrame and EndFrame the persistent GL quad state
   * (program, VBO, vertex-attrib pointers, depth/stencil/scissor/cull
   * disables, sampler uniform) is emitted once for the first quad-path
   * composite and torn down on EndFrame, so subsequent quad composites
   * within the frame skip ~13 redundant GL calls each. If BeginFrame is
   * not called, CompositeToDefault keeps its per-call setup+teardown
   * behavior for one-off compositions.
   *
   * Calls must be balanced. Re-entrancy is not supported.
   */
  void BeginFrame();
  void EndFrame();

  /**
   * @brief Have the driver let go of the texture last composited.
   *
   * Unbinding it is not enough on Mesa: the driver keeps the last draw's
   * textures until another draw samples one, and Flutter's often do not.  V3D
   * cannot sample a linear buffer and copies it whole for each draw it is held
   * in, unused or not.  Call it after the last composite of a present, with the
   * framebuffer that was drawn into.  Draws nothing.
   */
  void ForgetTexture(GLuint fbo);

 private:
  const GlCaps* caps_;

  // Fallback quad resources (lazy-initialized on first use).
  bool quad_initialized_{false};
  GLuint program_{0};
  GLuint small_tex_{0};  // ForgetTexture
  GLuint vbo_{0};
  // The vertices of a quad drawn as pieces (QuadMask::parts), rewritten for
  // each such draw.
  GLuint parts_vbo_{0};
  // Reused from layer to layer, so drawing in pieces does not allocate each
  // frame: the mask, the pieces it is cut into, and the vertices sent.
  QuadMask scratch_mask_;
  std::vector<ClipPiece> scratch_pieces_;
  ClipPiecesCache piece_cache_;
  std::vector<GLfloat> scratch_verts_;
  // The vertex array object the self-contained programs draw with, where the
  // context has them. See CompositeViaQuadProgram.
  GLuint quad_vao_{0};
  GLint attr_pos_{-1};
  GLint attr_uv_{-1};
  GLint uni_tex_{-1};

  // Per-frame batching state. frame_open_ is toggled by BeginFrame/EndFrame;
  // persistent_state_emitted_ tracks whether the once-per-frame setup has
  // actually been issued (deferred until the first quad-path composite, so
  // a frame composed entirely of blit-path layers pays nothing).
  bool frame_open_{false};
  bool persistent_state_emitted_{false};
  bool blend_enabled_{false};
  GLuint bound_tex_{0};

  bool EnsureQuad();
  // The uniforms of a program's rounded-rect mask (kMaskSrc).
  struct MaskUniforms {
    GLint pos_u{-1};
    GLint pos_v{-1};
    GLint rrect{-1};
    GLint radii_top{-1};
    GLint radii_bottom{-1};
    GLint st_clamp{-1};
    GLint clip_map{-1};
    GLint clip_rect{-1};
    GLint clip_radii{-1};
    GLint clip_count{-1};
  };
  // A quad program drawn outside the frame-batched path: the external-sampler
  // one, and the two built to cut corners to a rounded clip. id 0 is a program
  // that is not there.
  struct QuadProgram {
    GLuint id{0};
    GLint attr_pos{-1};
    GLint attr_uv{-1};
    GLint attr_mask{-1};
    GLint attr_w{-1};
    GLint attr_edge{-1};
    GLint uni_tex{-1};
    GLint uni_uv_u{-1};
    GLint uni_uv_v{-1};
    GLint uni_opaque{-1};
    GLint uni_alpha{-1};
    MaskUniforms mask;
  };
  // Builds mask_, and when the driver has GL_OES_EGL_image_external, external_
  // and external_mask_. One that cannot be built is left at id 0.
  void BuildSelfContainedPrograms();
  static QuadProgram BuildQuadProgram(bool external, bool mask, size_t clips);
  // Draws with @p p, its texture bound to @p target, setting up and tearing
  // down all of its own state.
  void CompositeViaQuadProgram(const QuadProgram& p,
                               GLenum target,
                               GLuint tex,
                               GLint dst_x,
                               GLint dst_y,
                               GLsizei dst_w,
                               GLsizei dst_h,
                               bool blend,
                               const UvAffine& uv,
                               bool opaque,
                               float alpha,
                               const QuadMask* mask);
  // One layer of a transformed view (CompositeSurfaceLayers' @p map), drawn
  // as its quad. False when nothing of it shows.
  bool CompositeLayerThrough(GLuint dst_fbo,
                             const ICompositorSurface::GlLayerTexture& t,
                             const RectI& view,
                             GLint fb_height,
                             bool target_top_first,
                             bool under,
                             const DisplayRotation* rotation,
                             const RectI* clip,
                             float alpha,
                             const RoundedRect* rounded,
                             const ViewMap& map,
                             const ClipShapes* shapes);
  // @external selects the samplerExternalOES program and the
  // GL_TEXTURE_EXTERNAL_OES bind target, which planar YUV requires.
  void CompositeViaQuad(GLuint src_color_tex,
                        GLint dst_x,
                        GLint dst_y,
                        GLsizei dst_w,
                        GLsizei dst_h,
                        bool blend,
                        const UvAffine& uv,
                        bool opaque,
                        bool external,
                        float alpha,
                        const QuadMask* mask);
  // The texture coordinates the legacy flip_y flag stood for: a top-first
  // texture needs none, a bottom-first one (a GL render target) a V flip.
  static UvAffine UvForFlip(bool flip_y);
  // Upload @p uv, @p opaque and @p alpha to a program's uniforms.
  static void SetLayerUniforms(GLint uni_uv_u,
                               GLint uni_uv_v,
                               GLint uni_opaque,
                               GLint uni_alpha,
                               const UvAffine& uv,
                               bool opaque,
                               float alpha);
  static MaskUniforms GetMaskUniforms(GLuint program);
  // Upload @p mask to a masked program's mask uniforms.
  static void SetMaskUniforms(const MaskUniforms& u, const QuadMask& mask);
  void EmitPersistentQuadState();
  void TearDownPersistentQuadState();

  // u = dot(u_uv_u, (s, t, 1)), v = dot(u_uv_v, (s, t, 1)); see UvAffine.
  GLint uni_uv_u_{-1};
  GLint uni_uv_v_{-1};
  GLint uni_opaque_{-1};
  GLint uni_alpha_{-1};

  // The external-sampler variant. A planar YUV dma-buf is bound to
  // GL_TEXTURE_EXTERNAL_OES and can only be read through this program;
  // sampling it with the sampler2D one yields the luma plane in red.
  QuadProgram external_;
  // program_ and external_ built to cut corners to a rounded clip.
  QuadProgram mask_;
  QuadProgram external_mask_;
  // How many clip shapes the masked programs take (ClipShapes::kMax at most).
  size_t clip_slots_{0};
};
