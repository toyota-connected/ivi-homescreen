/*
 * Copyright 2021-2022 Toyota Connected North America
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

#include <array>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <shell/platform/embedder/embedder.h>

#include "config/common.h"

class Egl {
 public:
  /// @param window_samples MSAA sample count wanted for the window surface
  ///        (0, 2, 4 or 8). When the driver has no config at that count, the
  ///        next lower one is tried, down to 0 -- see WindowSamples().
  Egl(void* native_display,
      int buffer_size,
      bool debug,
      uint32_t window_samples = 0);

  ~Egl();

  /**
   * @brief Clear an EGL rendering context
   * @return bool
   * @retval true Normal end
   * @retval false Abnormal end
   * @relation
   * wayland
   */
  bool ClearCurrent() const;

  /**
   * @brief Attach an EGL rendering context to EGL surface
   * @return bool
   * @retval true Normal end
   * @retval false Abnormal end
   * @relation
   * wayland
   */
  bool MakeCurrent() const;

  /**
   * @brief Post EGL surface color buffer to a native window
   * @return bool
   * @retval true Normal end
   * @retval false Abnormal end
   * @relation
   * wayland
   */
  bool SwapBuffers() const;

  /**
   * @brief Attach an EGL rendering context to EGL surface by specifying
   * Resource content
   * @return bool
   * @retval true Normal end
   * @retval false Abnormal end
   * @relation
   * wayland
   */
  bool MakeResourceCurrent() const;

  /**
   * @brief Attach an EGL rendering context to EGL surface by specifying Texture
   * content
   * @return bool
   * @retval true Normal end
   * @retval false Abnormal end
   * @relation
   * wayland
   */
  bool MakeTextureCurrent() const;

  /**
   * @brief Create a new EGL window surface
   * @param[in] native_window The native window
   * @param[in] attrib_list Window surface attributes
   * @return EGLSurface
   * @retval An EGL window surface
   * @relation
   * wayland
   */
  EGLSurface create_egl_surface(void* native_window,
                                const EGLint* attrib_list) const;

  /**
   * @brief Function that returns a function pointer to
   * PFNEGLSETDAMAGEREGIONKHRPROC
   * @return PFNEGLSETDAMAGEREGIONKHRPROC
   * @retval nullptr if extensions are not supported
   * @relation
   * EGL
   */
  [[nodiscard]] PFNEGLSETDAMAGEREGIONKHRPROC GetSetDamageRegion() const {
    return m_pfSetDamageRegion;
  }

  /**
   * @brief Function that returns a function pointer to
   * PFNEGLSWAPBUFFERSWITHDAMAGEEXTPROC
   * @return PFNEGLSWAPBUFFERSWITHDAMAGEEXTPROC
   * @retval nullptr if extensions are not supported
   * @relation
   * EGL
   */
  [[nodiscard]] PFNEGLSWAPBUFFERSWITHDAMAGEEXTPROC GetSwapBuffersWithDamage()
      const {
    return m_pfSwapBufferWithDamage;
  }

  /**
   * @brief Function that returns if GL Ext Buffer Age is supported
   * @return bool
   * @retval true if extension is available
   * @relation
   * EGL
   */
  [[nodiscard]] bool HasExtBufferAge() const {
    return m_has_egl_ext_buffer_age;
  }

  /**
   * @brief Auxiliary function used to transform a FlutterRect into the format
   * that is expected by the EGL functions
   * @param[in] rect FlutterRect
   * @return array of EGLint
   * @retval if extension is present
   * @relation
   * EGL
   */
  [[nodiscard]] std::array<EGLint, 4> RectToInts(const FlutterRect& rect) const;

  [[nodiscard]] EGLDisplay GetDisplay() const { return m_dpy; }

  [[nodiscard]] EGLConfig GetConfig() const { return m_config; }

  /// Sample count of the EGLConfig chosen for the window surface. 0 when
  /// multisampling is off or unavailable. Only meaningful after construction.
  [[nodiscard]] uint32_t WindowSamples() const { return m_window_samples; }

  [[nodiscard]] EGLContext GetTextureContext() const {
    return m_texture_context;
  }

 protected:
  EGLSurface m_egl_surface{};

  /**
   * @brief Unbind and destroy the three EGL contexts and terminate the
   * display. Idempotent: safe to call more than once and a no-op once the
   * display has been terminated. Must run only after every thread that could
   * have a context current (notably the Flutter rasterizer) has been joined.
   * @relation wayland
   */
  void ReleaseContexts();

 private:
  // Makes |context| current on this thread, if it is not already.  Logs and
  // returns false if EGL refuses, as it does when another thread has it.
  bool BindContext(EGLSurface surface,
                   EGLContext context,
                   const char* what) const;

  EGLConfig m_config{};
  EGLContext m_texture_context{};

  /// EGL_SAMPLES of the chosen config (see WindowSamples()).
  uint32_t m_window_samples{0};

  int m_buffer_size{};

  EGLDisplay m_dpy{};
  EGLContext m_context{};
  EGLContext m_resource_context{};

  EGLint m_major{};
  EGLint m_minor{};

  PFNEGLSWAPBUFFERSWITHDAMAGEEXTPROC m_pfSwapBufferWithDamage{};
  PFNEGLSETDAMAGEREGIONKHRPROC m_pfSetDamageRegion{};
  bool m_has_egl_ext_buffer_age{};

  /**
   * @brief Auxiliary function used to check if the given list of extensions
   * contains the requested extension name.
   * @param[in] extensions EGL display
   * @param[in] name name of extension
   * @return bool
   * @retval if extension is present
   * @relation
   * EGL
   */
  static bool HasEGLExtension(const char* extensions, const char* name);

  /**
   * @brief Auxiliary function used to check if the GL extension
   * is available.
   * @param[in] name name of extension
   * @return bool
   * @retval if extension is present
   * @relation
   * EGL
   */
  static bool HasGLExtension(const char* name);

  /**
   * @brief Report the contents of EGL attributes and frame buffer
   * configurations
   * @return void
   * @relation
   * wayland
   */
  void ReportGlesAttributes() const;

  /**
   * @brief Debug callback function to output error details
   * @param[in] error Error code
   * @param[in] command Commands in case of error
   * @param[in] messageType Type of message when an error occurs
   * @param[in] threadLabel Thread label when error occurs
   * @param[in] objectLabel Object label when an error occurs
   * @param[in] message Error message
   * @return void
   * @relation
   * internal
   */
  static void sDebugCallback(EGLenum error,
                             const char* command,
                             EGLint messageType,
                             EGLLabelKHR threadLabel,
                             EGLLabelKHR objectLabel,
                             const char* message);

  /**
   * @brief Initialize of EGL KHR_debug
   * @param[in] extensions string of EGL extensions
   * @return void
   * @relation
   * wayland
   */
  static void EGL_KHR_debug_init(const char* extensions);

  /**
   * @brief Print a list of extensions, with word-wrapping
   * @param[in] dpy List of extensions
   * @return void
   * @relation
   * internal
   */
  static void print_extension_list(const EGLDisplay& dpy);

  // Picks a config matching @p attrib_list with exactly @p samples samples
  // and at least m_buffer_size bits. @p quiet: a miss is expected (a probe),
  // so it is not logged.
  bool GetConfig(const EGLint* attrib_list,
                 std::vector<EGLConfig>& configs,
                 uint32_t samples,
                 bool quiet);
};
