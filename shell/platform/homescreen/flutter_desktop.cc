// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter_desktop_plugin_registrar.h"
#include "flutter_desktop_texture_registrar.h"
#include "logging/logging.h"
#include "messenger_wait.h"
#include "texture_span.h"

#include "flutter_homescreen.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <asio/post.hpp>

#include "config/common.h"  // BUILD_COMPOSITOR
#include "flutter_desktop_engine_state.h"
#include "flutter_desktop_messenger.h"
#include "flutter_desktop_view.h"
#include "flutter_desktop_view_controller_state.h"
#include "platform/homescreen/platform_views/platform_view_host.h"
#include "platform/homescreen/platform_views/platform_view_registry.h"

#include "backend/backend.h"
#include "text_input_plugin.h"
#if ENABLE_OSGI
#include "osgi/osgi_bridge_plugin.h"
#endif
#include "view/flutter_view.h"

#include "libflutter_engine.h"

#if !defined(GL_RGBA8)
#define GL_RGBA8 0x8058
#endif

struct FlutterDesktopEngineState;
struct FlutterDesktopView;

static_assert(FLUTTER_ENGINE_VERSION == 1, "Engine version does not match");

// Populates |state|'s helper object fields that are common to normal and
// headless mode.
//
void SetUpCommonEngineState(FlutterDesktopEngineState* state,
                            FlutterView* view) {
  // Messaging.
  state->messenger = FlutterDesktopMessengerReferenceOwner(
      FlutterDesktopMessengerAddRef(new FlutterDesktopMessenger()),
      &FlutterDesktopMessengerRelease);
  state->messenger->SetEngine(state);
  state->message_dispatcher =
      std::make_unique<flutter::IncomingMessageDispatcher>(
          state->messenger.get());

  // Plugins.
  state->plugin_registrar = std::make_unique<FlutterDesktopPluginRegistrar>();
  state->plugin_registrar->engine = state;
  state->internal_plugin_registrar =
      std::make_unique<flutter::PluginRegistrar>(state->plugin_registrar.get());

  // Textures.
  state->texture_registrar = std::make_unique<FlutterDesktopTextureRegistrar>();
  state->texture_registrar->engine = state;

  // System channel handler.
  state->platform_handler = std::make_unique<PlatformHandler>(
      state->internal_plugin_registrar->messenger(), view);
  state->ihs_platform_handler = std::make_unique<IhsPlatformHandler>(
      state->internal_plugin_registrar->messenger(), view);

#if BUILD_COMPOSITOR
  // Platform views compose through the compositor, so the subsystem lives with
  // BUILD_COMPOSITOR (a core shell feature), independent of the external
  // plugins framework. Registry owns id->instance lifecycle + factories; the
  // handler is the channel adapter over it.
  state->platform_view_registry = std::make_unique<PlatformViewRegistry>(state);
  state->platform_views_handler = std::make_unique<PlatformViewsHandler>(
      state->internal_plugin_registrar->messenger(), state);
#endif
  // Front the registry + backend to out-of-tree FFI plugins via the ihs_shared
  // platform-view host (ihs_pv_*). Without the compositor the host answers
  // only the context and asset queries, which a texture plugin needs on either
  // backend.
  InstallPlatformViewHost(state);

  // Mouse Cursor handler.
  state->mouse_cursor_handler = std::make_unique<MouseCursorHandler>(
      state->internal_plugin_registrar->messenger(), view);

  // Logging handler.
  state->logging_handler = std::make_unique<LoggingHandler>(
      state->internal_plugin_registrar->messenger(), view);

#if BUILD_WATCHDOG
  // Watchdog plugin.
  state->watchdog_handler = std::make_unique<WatchdogPlugin>(
      state->internal_plugin_registrar->messenger());
#endif

#if ENABLE_OSGI
  // OSGi bridge. Registered on every engine, including the one serving a
  // non-OSGi view: which engine hosts a bundle is decided by the Dart side
  // calling init, not by the shell, so the channel has to exist wherever a
  // bundle might be loaded.
  state->osgi_bridge_handler = std::make_unique<ihs::osgi::OsgiBridgePlugin>(
      state->internal_plugin_registrar->messenger());
#endif
}

FlutterDesktopEngineRef FlutterDesktopGetEngine(
    FlutterDesktopWindowControllerRef controller) {
  return controller->engine_state;
}

FlutterDesktopPluginRegistrarRef FlutterDesktopGetPluginRegistrar(
    FlutterDesktopEngineRef engine,
    const char* /* plugin_name */) {
  // Currently, one registrar acts as the registrar for all plugins, so the
  // name is ignored. It is part of the API to reduce churn in the future when
  // aligning more closely with the Flutter registrar system.
  return engine->plugin_registrar.get();
}

void FlutterDesktopPluginRegistrarEnableInputBlocking(
    FlutterDesktopPluginRegistrarRef registrar,
    const char* channel) {
  registrar->engine->message_dispatcher->EnableInputBlockingForChannel(channel);
}

FlutterDesktopMessengerRef FlutterDesktopPluginRegistrarGetMessenger(
    FlutterDesktopPluginRegistrarRef registrar) {
  return registrar->engine->messenger.get();
}

const char* FlutterDesktopPluginRegistrarGetFlutterAssetFolder(
    FlutterDesktopPluginRegistrarRef registrar) {
  return registrar->engine->flutter_asset_directory.c_str();
}

void FlutterDesktopPluginRegistrarSetDestructionHandler(
    FlutterDesktopPluginRegistrarRef registrar,
    FlutterDesktopOnPluginRegistrarDestroyed callback) {
  registrar->destruction_handler = callback;
}

FlutterDesktopEngineRef FlutterDesktopPluginRegistrarGetEngine(
    FlutterDesktopPluginRegistrarRef registrar) {
  return registrar->engine;
}

FlutterDesktopWindowRef FlutterDesktopPluginRegistrarGetWindow(
    FlutterDesktopPluginRegistrarRef registrar) {
  FlutterDesktopViewControllerState const* controller =
      registrar->engine->view_controller;
  if (!controller) {
    return nullptr;
  }
  return controller->view_wrapper.get();
}

// Posts a send to the platform thread.  The channel and message are copied:
// the caller stops waiting once teardown detaches the engine (see
// WaitForPostedSend), and its buffers may be gone by the time this runs.  The
// engine is read from the messenger when the task runs, not when it is posted,
// so a send that runs after teardown detached it sends nothing; the handle
// captured at post time may by then belong to a shut-down engine.
static std::future<bool> PostMessengerSendWithReply(
    FlutterDesktopMessengerRef messenger,
    FlutterDesktopEngineState* engine,
    const char* channel,
    const uint8_t* message,
    const size_t message_size,
    const FlutterDesktopBinaryReply reply,
    void* user_data) {
  const auto promise(std::make_shared<std::promise<bool>>());
  auto promise_future(promise->get_future());
  messenger->AddRef();
  std::shared_ptr<FlutterDesktopMessenger> keep(
      messenger, [](FlutterDesktopMessenger* m) { m->Release(); });
  post(*engine->platform_task_runner->GetStrandContext(),
       [keep = std::move(keep), promise, channel_copy = std::string(channel),
        data = std::vector<uint8_t>(message, message + message_size), reply,
        user_data]() {
         FLUTTER_API_SYMBOL(FlutterEngine) flutter_engine = nullptr;
         {
           std::scoped_lock lock(keep->GetMutex());
           if (const auto* e = keep->GetEngine(); e != nullptr) {
             flutter_engine = e->flutter_engine;
           }
         }
         if (flutter_engine == nullptr) {
           promise->set_value(false);
           return;
         }
         FlutterPlatformMessageResponseHandle* response_handle = nullptr;
         if (reply != nullptr && user_data != nullptr) {
           const FlutterEngineResult result =
               LibFlutterEngine->PlatformMessageCreateResponseHandle(
                   flutter_engine, reply, user_data, &response_handle);
           if (result != kSuccess) {
             ihs::log::error("Failed to create response handle");
             promise->set_value(false);
             return;
           }
         }

         const FlutterPlatformMessage platform_message = {
             sizeof(FlutterPlatformMessage),
             channel_copy.c_str(),
             data.data(),
             data.size(),
             response_handle,
         };
         const FlutterEngineResult message_result =
             LibFlutterEngine->SendPlatformMessage(flutter_engine,
                                                   &platform_message);

         if (response_handle != nullptr) {
           LibFlutterEngine->PlatformMessageReleaseResponseHandle(
               flutter_engine, response_handle);
         }

         promise->set_value(message_result == kSuccess);
       });
  return promise_future;
}

bool FlutterDesktopMessengerSendWithReply(FlutterDesktopMessengerRef messenger,
                                          const char* channel,
                                          const uint8_t* message,
                                          const size_t message_size,
                                          const FlutterDesktopBinaryReply reply,
                                          void* user_data) {
  // The singleton plugin_common_glib::MainLoop outlives the engine; its
  // glib thread can dispatch a pending gst bus message to OnBusMessage
  // on a freed VideoPlayer after teardown, which lands here via
  // EventSink::Success → BinaryMessenger::Send. ~FlutterView calls
  // SetEngine(nullptr) on the messenger before m_state destructs; we
  // bail on null engine here so that late callbacks don't deref freed
  // state. The lock is held only for the read — releasing it before
  // f.wait() below, otherwise SetEngine(nullptr) and the wait deadlock
  // each other (wait can't complete during shutdown).  A send posted from
  // another thread is waited for only until teardown detaches the engine.
  FlutterDesktopEngineState* engine = nullptr;
  {
    std::scoped_lock lock(messenger->GetMutex());
    engine = messenger->GetEngine();
  }
  if (engine == nullptr || engine->platform_task_runner == nullptr) {
    return false;
  }
  if (const auto task_runner = engine->platform_task_runner;
      task_runner->IsThreadEqual(pthread_self())) {
    FlutterPlatformMessageResponseHandle* response_handle = nullptr;
    if (reply != nullptr && user_data != nullptr) {
      const FlutterEngineResult result =
          LibFlutterEngine->PlatformMessageCreateResponseHandle(
              messenger->GetEngine()->flutter_engine, reply, user_data,
              &response_handle);
      if (result != kSuccess) {
        ihs::log::error("Failed to create response handle");
        return false;
      }
    }

    const FlutterPlatformMessage platform_message = {
        sizeof(FlutterPlatformMessage),
        channel,
        message,
        message_size,
        response_handle,
    };

    const FlutterEngineResult message_result =
        LibFlutterEngine->SendPlatformMessage(
            messenger->GetEngine()->flutter_engine, &platform_message);

    if (response_handle != nullptr) {
      LibFlutterEngine->PlatformMessageReleaseResponseHandle(
          messenger->GetEngine()->flutter_engine, response_handle);
    }

    return message_result == kSuccess;
  }

  // Off the platform thread: post.  The posted task owns copies of the
  // channel and the message, so a send that wants no reply (an EventSink's
  // events, for one) returns as soon as it is posted.  Waiting for it here
  // deadlocks whenever the platform thread is itself waiting on the sender:
  // a plugin that holds a lock while it sends, and whose platform-thread
  // handler takes that lock (video_player_linux's event stream cancel at
  // dispose), or a streaming thread that sends while the platform thread
  // stops its pipeline.  The posts run in order on the platform thread, so
  // the messages keep their order.
  auto f = PostMessengerSendWithReply(messenger, engine, channel, message,
                                      message_size, reply, user_data);
  if (reply == nullptr) {
    return true;
  }
  // A reply was asked for: wait for the result -- but not past teardown.
  // ~FlutterView detaches the engine before it stops the engine; from then
  // on the platform thread is busy tearing down and may never run the post,
  // and a caller blocked here stalls everything waiting on it in turn.
  return WaitForPostedSend(
      f,
      [messenger] {
        std::scoped_lock lock(messenger->GetMutex());
        return messenger->GetEngine() == nullptr;
      },
      std::chrono::milliseconds(20));
}

bool FlutterDesktopMessengerSend(FlutterDesktopMessengerRef messenger,
                                 const char* channel,
                                 const uint8_t* message,
                                 const size_t message_size) {
  return FlutterDesktopMessengerSendWithReply(messenger, channel, message,
                                              message_size, nullptr, nullptr);
}

void FlutterDesktopMessengerSendResponse(
    FlutterDesktopMessengerRef messenger,
    const FlutterDesktopMessageResponseHandle* handle,
    const uint8_t* data,
    const size_t data_length) {
  LibFlutterEngine->SendPlatformMessageResponse(
      messenger->GetEngine()->flutter_engine, handle, data, data_length);
}

void FlutterDesktopMessengerSetCallback(FlutterDesktopMessengerRef messenger,
                                        const char* channel,
                                        FlutterDesktopMessageCallback callback,
                                        void* user_data) {
  FlutterDesktopEngineState* engine = nullptr;
  {
    std::scoped_lock lock(messenger->GetMutex());
    engine = messenger->GetEngine();
  }
  // Null once ~FlutterView has begun; a plugin destructor clearing its
  // channel handler then has nothing to clear.
  if (engine == nullptr || engine->message_dispatcher == nullptr) {
    return;
  }
  engine->message_dispatcher->SetMessageCallback(channel, callback, user_data);
}

void DestroyPluginsAfterEngineShutdown(FlutterDesktopEngineState* state) {
  if (state == nullptr) {
    return;
  }
  // FlutterEngineShutdown freed the engine.  Drop the handle, under the lock
  // the texture registrar reads it with, so nothing a plugin destructor calls
  // hands it back to the engine API.
  if (state->texture_registrar) {
    std::scoped_lock lock(state->texture_registrar->texture_mutex);
    state->flutter_engine = nullptr;
  } else {
    state->flutter_engine = nullptr;
  }
  FlutterDesktopPluginRegistrar* registrar = state->plugin_registrar.get();
  if (registrar == nullptr || registrar->destruction_handler == nullptr) {
    return;
  }
  // The client wrapper's handler destroys its PluginRegistrar, and with it
  // every plugin added to it.  Run it once.
  const auto handler = std::exchange(registrar->destruction_handler, nullptr);
  handler(registrar);
}

FlutterDesktopTextureRegistrarRef FlutterDesktopRegistrarGetTextureRegistrar(
    FlutterDesktopPluginRegistrarRef registrar) {
  return registrar->engine->texture_registrar.get();
}

bool FlutterDesktopPluginRegistrarGetEglContext(
    FlutterDesktopPluginRegistrarRef registrar,
    FlutterDesktopEglContext* out) {
  if (!out) {
    return false;
  }
  out->display = nullptr;
  out->config = nullptr;
  out->share_context = nullptr;
  if (!registrar || !registrar->engine || !registrar->engine->view_controller ||
      !registrar->engine->view_controller->view) {
    return false;
  }
  auto* backend = registrar->engine->view_controller->view->GetBackend();
  if (!backend) {
    return false;
  }
  BackendEglContext ctx{};
  if (!backend->GetEglContext(&ctx)) {
    return false;
  }
  out->display = ctx.display;
  out->config = ctx.config;
  out->share_context = ctx.share_context;
  return true;
}

namespace {

// Ids for textures the embedder mints (pixel-buffer, VkImage) live in a range
// disjoint from GL GPU-surface ids, which reuse the plugin-owned GLuint name
// (at most 32 bits), so they can never collide in the registry.
std::atomic<int64_t> g_next_embedder_texture_id{1LL << 48};

// The backend of the view this registrar's engine drives, or null while the
// view is not (or no longer) attached.
Backend* RegistrarBackend(const FlutterDesktopTextureRegistrar* registrar) {
  if (!registrar || !registrar->engine || !registrar->engine->view_controller ||
      !registrar->engine->view_controller->view) {
    return nullptr;
  }
  return registrar->engine->view_controller->view->GetBackend();
}

}  // namespace

bool ExternalVulkanTextureFrameCallback(
    void* user_data,
    int64_t texture_id,
    size_t width,
    size_t height,
    FlutterVulkanExternalTexture* texture_out) {
  const auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (!state) {
    return false;
  }
  return PopulateExternalVulkanTextureFrame(
      state->texture_registrar.get(), texture_id, width, height, texture_out);
}

namespace {

// Registers `id` with the engine on the platform thread, which the engine
// expects (#959).  `lock` holds texture_mutex and is released while waiting,
// so a register or unregister already running there can take it.  The entry
// for `id` is in the registry before this is called.
bool RegisterWithEngine(FlutterDesktopTextureRegistrarRef texture_registrar,
                        std::unique_lock<std::mutex>& lock,
                        const int64_t id) {
  auto* state = texture_registrar->engine;
  if (state->platform_task_runner == nullptr) {
    return kSuccess ==
           LibFlutterEngine->RegisterExternalTexture(state->flutter_engine, id);
  }
  lock.unlock();
  const auto result = state->platform_task_runner->RunSync([state, id]() {
    return LibFlutterEngine->RegisterExternalTexture(state->flutter_engine, id);
  });
  lock.lock();
  return result == kSuccess;
}

}  // namespace

int64_t FlutterDesktopTextureRegistrarRegisterExternalTexture(
    FlutterDesktopTextureRegistrarRef texture_registrar,
    const FlutterDesktopTextureInfo* texture_info) {
  std::unique_lock<std::mutex> lock(texture_registrar->texture_mutex);
  int64_t result = -1;

  if (texture_info->type == kFlutterDesktopPixelBufferTexture) {
    const auto& pb_config = texture_info->pixel_buffer_config;
    if (!pb_config.callback) {
      ihs::log::error(
          "RegisterExternalTexture: pixel_buffer_config.callback is null");
      return result;
    }

    const int64_t id = g_next_embedder_texture_id.fetch_add(1);

    auto desc = std::make_unique<GL_TEXTURE_2D_DESC>();
    desc->target = 0;
    desc->name = 0;
    desc->format = 0;
    desc->width = 0;
    desc->height = 0;
    desc->visible_width = 0;
    desc->visible_height = 0;
    desc->release_callback = nullptr;
    desc->release_context = nullptr;
    desc->pixel_buffer_callback = pb_config.callback;
    desc->pixel_buffer_user_data = pb_config.user_data;

    texture_registrar->texture_registry[id] = std::move(desc);

    IHS_TRACE("RegisterExternalTexture (pixel-buffer): {}, {}",
              fmt::ptr(texture_registrar->engine->flutter_engine), id);
    if (RegisterWithEngine(texture_registrar, lock, id)) {
      result = id;
    } else {
      texture_registrar->texture_registry.erase(id);
    }
  } else if (texture_info->type == kFlutterDesktopGpuSurfaceTexture) {
    const auto& gpu_surface_config = texture_info->gpu_surface_config;
    if (gpu_surface_config.type == kFlutterDesktopGpuSurfaceTypeVkImage) {
      if (!gpu_surface_config.callback) {
        ihs::log::error(
            "RegisterExternalTexture: gpu_surface_config.callback is null");
        return result;
      }
      if (texture_registrar->shutting_down.load(std::memory_order_acquire)) {
        return result;
      }
      // The engine samples the image on its own VkDevice, so only a Vulkan
      // backend can resolve it.
      BackendVulkanContext vk{};
      Backend* backend = RegistrarBackend(texture_registrar);
      if (!backend || !backend->GetVulkanContext(&vk)) {
        ihs::log::error(
            "RegisterExternalTexture: kFlutterDesktopGpuSurfaceTypeVkImage "
            "requires a Vulkan backend");
        return result;
      }

      // Unlike the GL path, the callback is not invoked here: it runs on
      // every engine resolve and names the image current at that time.
      auto texture = std::make_shared<VkImageTexture>();
      texture->callback = gpu_surface_config.callback;
      texture->user_data = gpu_surface_config.user_data;
      texture->allow_ycbcr = vk.sampler_ycbcr_conversion;
      texture->max_image_dimension = QueryMaxImageDimension2D(
          vk.get_instance_proc_addr, vk.instance, vk.physical_device);

      const int64_t id = g_next_embedder_texture_id.fetch_add(1);
      auto desc = std::make_unique<GL_TEXTURE_2D_DESC>();
      desc->vk_image = std::move(texture);
      texture_registrar->texture_registry[id] = std::move(desc);

      IHS_TRACE("RegisterExternalTexture (VkImage): {}, {}",
                fmt::ptr(texture_registrar->engine->flutter_engine), id);
      if (RegisterWithEngine(texture_registrar, lock, id)) {
        result = id;
      } else {
        texture_registrar->texture_registry.erase(id);
        ihs::log::error("Failed to Register Texture");
      }
      return result;
    }
    if (gpu_surface_config.type ==
        kFlutterDesktopGpuSurfaceTypeGlTexture2DPerFrame) {
      if (!gpu_surface_config.callback) {
        ihs::log::error(
            "RegisterExternalTexture: gpu_surface_config.callback is null");
        return result;
      }
      if (texture_registrar->shutting_down.load(std::memory_order_acquire)) {
        return result;
      }
      // The engine samples the texture in its own GL context, so only a
      // backend that renders with OpenGL can resolve it. Refused before
      // anything is recorded or the producer is called.
      BackendVulkanContext vk{};
      Backend* backend = RegistrarBackend(texture_registrar);
      if (!backend || backend->GetVulkanContext(&vk) ||
          !backend->SamplesExternalTextures()) {
        ihs::log::error(
            "RegisterExternalTexture: "
            "kFlutterDesktopGpuSurfaceTypeGlTexture2DPerFrame requires an "
            "OpenGL backend");
        return result;
      }

      // As with a VkImage texture, the callback is not invoked here: it runs
      // at each engine resolve and names the texture current at that time.
      auto texture = std::make_shared<PerFrameTexture>();
      texture->callback = gpu_surface_config.callback;
      texture->user_data = gpu_surface_config.user_data;

      const int64_t id = g_next_embedder_texture_id.fetch_add(1);
      auto desc = std::make_unique<GL_TEXTURE_2D_DESC>();
      desc->gl_per_frame = std::move(texture);
      texture_registrar->texture_registry[id] = std::move(desc);

      IHS_TRACE("RegisterExternalTexture (GL per frame): {}, {}",
                fmt::ptr(texture_registrar->engine->flutter_engine), id);
      if (RegisterWithEngine(texture_registrar, lock, id)) {
        result = id;
      } else {
        texture_registrar->texture_registry.erase(id);
        ihs::log::error("Failed to Register Texture");
      }
      return result;
    }
    if (gpu_surface_config.type != kFlutterDesktopGpuSurfaceTypeGlTexture2D) {
      ihs::log::error(
          "RegisterExternalTexture: only "
          "kFlutterDesktopGpuSurfaceTypeGlTexture2D, "
          "kFlutterDesktopGpuSurfaceTypeGlTexture2DPerFrame "
          "and kFlutterDesktopGpuSurfaceTypeVkImage are supported");
      return result;
    }

    // get the client defined descriptor
    const auto descriptor =
        gpu_surface_config.callback(0, 0, gpu_surface_config.user_data);

    if (!descriptor->handle) {
      ihs::log::critical(
          "Descriptor handle is not set.  Assign the address of the texture_id "
          "variable.");
      return result;
    }
    if (descriptor->struct_size != sizeof(FlutterDesktopGpuSurfaceDescriptor)) {
      ihs::log::critical(
          "Descriptor struct_size is not valid.  Set struct_size to "
          "sizeof(FlutterDesktopGpuSurfaceTextureConfig)"
          "is another problem.");
      return result;
    }

    GLuint id = *static_cast<GLuint*>(descriptor->handle);

    // check for existing entry
    for (auto& [fst, snd] : texture_registrar->texture_registry) {
      if (fst == id) {
        snd.reset();
        texture_registrar->texture_registry.erase(id);
        break;
      }
    }

    texture_registrar->texture_registry[id] =
        std::make_unique<GL_TEXTURE_2D_DESC>();
    const auto& val = texture_registrar->texture_registry[id];
    val->name = static_cast<uint32_t>(id);
    val->width = static_cast<uint32_t>(descriptor->width);
    val->height = static_cast<uint32_t>(descriptor->height);
    val->release_callback = descriptor->release_callback;
    val->release_context = descriptor->release_context;
    val->target = GL_TEXTURE_2D;
    val->format = GL_RGBA8;

    IHS_TRACE("RegisterExternalTexture: {}, {}",
              fmt::ptr(texture_registrar->engine->flutter_engine), id);
    if (RegisterWithEngine(texture_registrar, lock, id)) {
      result = id;
    }
  }
  if (result < 0) {
    ihs::log::error("Failed to Register Texture");
  }
  return result;
}

void FlutterDesktopTextureRegistrarUnregisterExternalTexture(
    FlutterDesktopTextureRegistrarRef texture_registrar,
    const int64_t texture_id,
    void (*callback)(void* user_data),
    void* user_data) {
  std::unique_ptr<GL_TEXTURE_2D_DESC> removed;
  // On the platform thread (#959), and before taking texture_mutex, which a
  // register running there may hold.
  if (auto* state = texture_registrar->engine;
      state->platform_task_runner != nullptr) {
    state->platform_task_runner->RunSync([state, texture_id]() {
      return LibFlutterEngine->UnregisterExternalTexture(state->flutter_engine,
                                                         texture_id);
    });
  } else {
    LibFlutterEngine->UnregisterExternalTexture(
        texture_registrar->engine->flutter_engine, texture_id);
  }
  {
    std::scoped_lock<std::mutex> lock(texture_registrar->texture_mutex);
    if (const auto it = texture_registrar->texture_registry.find(texture_id);
        it != texture_registrar->texture_registry.end()) {
      removed = std::move(it->second);
      texture_registrar->texture_registry.erase(it);
    }
  }

  if (removed && (removed->vk_image || removed->gl_per_frame)) {
    // The engine may still be sampling this texture's last frame; complete
    // the unregistration once it has released every frame, so the plugin
    // does not free an image (or its release context) still in use.
    const auto& per_frame =
        removed->vk_image ? removed->vk_image : removed->gl_per_frame;
    if (!RetirePerFrameTexture(per_frame, callback, user_data)) {
      ihs::log::warn(
          "UnregisterExternalTexture: {} texture {} unregistered without "
          "a completion callback while the engine still holds its frames; "
          "their release callbacks will run after this call returns",
          removed->vk_image ? "VkImage" : "per-frame GL", texture_id);
    }
    return;
  }

  if (removed) {
    // Pixel-buffer textures: the embedder owns the GL texture, so free it
    // under a currently-made texture context. Guard the full backend chain
    // in case the engine is mid-teardown.
    //
    // GLESv2 is only linked into the final binary when a GL-based backend
    // is enabled (Wayland EGL, DRM KMS EGL). Wayland Vulkan
    // builds don't link it and don't produce GL pixel-buffer textures at
    // runtime — but the linker still needs the glDeleteTextures symbol
    // unless we compile this branch out.
    if (removed->pixel_buffer_callback && removed->name != 0) {
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_DRM_KMS_EGL
      Backend* backend = nullptr;
      if (texture_registrar->engine &&
          texture_registrar->engine->view_controller &&
          texture_registrar->engine->view_controller->view) {
        backend =
            texture_registrar->engine->view_controller->view->GetBackend();
      }
      if (backend && backend->TextureMakeCurrent()) {
        GLuint name = removed->name;
        glDeleteTextures(1, &name);
        backend->TextureClearCurrent();
      } else {
        ihs::log::warn(
            "UnregisterExternalTexture: backend texture context unavailable; "
            "GL texture {} leaked",
            removed->name);
      }
#else
      // No GL backend in this configuration; the texture was never
      // actually backed by a live GLuint. Nothing to free.
      (void)texture_registrar;
#endif
    }
    if (removed->release_callback != nullptr) {
      removed->release_callback(removed->release_context);
    }
  }
  if (callback != nullptr) {
    callback(user_data);
  }
}

bool FlutterDesktopTextureRegistrarMarkExternalTextureFrameAvailable(
    FlutterDesktopTextureRegistrarRef texture_registrar,
    int64_t texture_id) {
  if (texture_registrar->shutting_down.load(std::memory_order_acquire)) {
    return false;
  }
  IHS_TRACE("MarkExternalTextureFrameAvailable: {}, {}",
            fmt::ptr(texture_registrar->engine->flutter_engine), texture_id);
  auto* state = texture_registrar->engine;
  if (state->platform_task_runner == nullptr) {
    return kSuccess == LibFlutterEngine->MarkExternalTextureFrameAvailable(
                           state->flutter_engine, texture_id);
  }
  // Posted, not waited for: streaming threads call this holding their own
  // locks, which the platform thread may be waiting on (#959).  Re-checked
  // there, as teardown may have run while this was queued.
  state->platform_task_runner->Post([texture_registrar, state, texture_id]() {
    if (state->flutter_engine == nullptr ||
        texture_registrar->shutting_down.load(std::memory_order_acquire)) {
      return;
    }
    LibFlutterEngine->MarkExternalTextureFrameAvailable(state->flutter_engine,
                                                        texture_id);
  });
  return true;
}

bool FlutterDesktopTextureMakeCurrent(
    FlutterDesktopTextureRegistrarRef texture_registrar) {
  if (!TextureSpanEnterMake(texture_registrar)) {
    return false;
  }
  const auto backend =
      texture_registrar->engine->view_controller->view->GetBackend();
  IHS_TRACE("TextureMakeCurrent: {}", fmt::ptr(backend));
  const bool ok = backend->TextureMakeCurrent();
  TextureSpanLeaveMake(texture_registrar, ok);
  return ok;
}

bool FlutterDesktopTextureClearCurrent(
    FlutterDesktopTextureRegistrarRef texture_registrar) {
  if (!TextureSpanEnterClear(texture_registrar)) {
    return false;
  }
  const auto backend =
      texture_registrar->engine->view_controller->view->GetBackend();
  IHS_TRACE("TextureClearCurrent: {}", fmt::ptr(backend));
  const bool ok = backend->TextureClearCurrent();
  TextureSpanLeaveClear(texture_registrar);
  return ok;
}

bool FlutterDesktopTextureBeginWork(
    FlutterDesktopTextureRegistrarRef texture_registrar) {
  return TextureWorkBegin(texture_registrar);
}

void FlutterDesktopTextureEndWork(
    FlutterDesktopTextureRegistrarRef texture_registrar) {
  TextureWorkEnd(texture_registrar);
}

// Passes character input events to registered handlers.
void CharCallback(FlutterDesktopViewControllerState* view_state,
                  const unsigned int code_point) {
  ihs::log::info("CharCallback: {}", code_point);
  for (const auto& handler : view_state->keyboard_hook_handlers) {
    handler->CharHook(code_point);
  }
}

// Passes raw key events to registered handlers.
void KeyCallback(FlutterDesktopViewControllerState* view_state,
                 bool released,
                 xkb_keysym_t keysym,
                 uint32_t xkb_scancode,
                 const uint32_t modifiers) {
  ihs::log::debug("KeyCallback: released: {}, keysym: {}, xkb_scancode: {}",
                  released, keysym, xkb_scancode);
  for (const auto& handler : view_state->keyboard_hook_handlers) {
    handler->KeyboardHook(released, keysym, xkb_scancode, modifiers);
  }
}

// Notifies handlers that keyboard focus has been lost so they can clear any
// pressed-key tracking state.
void FocusLostCallback(FlutterDesktopViewControllerState* view_state) {
  for (const auto& handler : view_state->keyboard_hook_handlers) {
    handler->FocusLost();
  }
}

// Notifies handlers that the active XKB keymap has changed so they can
// recompute modifier bitmasks.
void KeymapChangedCallback(FlutterDesktopViewControllerState* view_state,
                           xkb_keymap* keymap) {
  for (const auto& handler : view_state->keyboard_hook_handlers) {
    handler->KeymapChanged(keymap);
  }
  // Also notify the TextInputPlugin (not in keyboard_hook_handlers).
  if (view_state->text_input_plugin) {
    view_state->text_input_plugin->KeymapChanged(keymap);
  }
}
