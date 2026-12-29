// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter_desktop_plugin_registrar.h"
#include "flutter_desktop_texture_registrar.h"
#include "logging/logging.h"
#include "texture_span.h"

#include "flutter_homescreen.h"

#include <algorithm>
#include <atomic>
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
  // backend, and posts tasks to the platform thread.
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

// Hands a message to the engine.  Platform thread only.  On success |reply|, if
// given, is called once with |user_data|; on failure it is not.
static bool SendToEngine(FLUTTER_API_SYMBOL(FlutterEngine) flutter_engine,
                         const char* channel,
                         const uint8_t* message,
                         const size_t message_size,
                         const FlutterDesktopBinaryReply reply,
                         void* user_data) {
  FlutterPlatformMessageResponseHandle* response_handle = nullptr;
  if (reply != nullptr && user_data != nullptr) {
    const FlutterEngineResult result =
        LibFlutterEngine->PlatformMessageCreateResponseHandle(
            flutter_engine, reply, user_data, &response_handle);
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
      LibFlutterEngine->SendPlatformMessage(flutter_engine, &platform_message);

  if (response_handle != nullptr) {
    LibFlutterEngine->PlatformMessageReleaseResponseHandle(flutter_engine,
                                                           response_handle);
  }
  return message_result == kSuccess;
}

// On the platform thread this sends at once and returns the result.  From any
// other thread it posts the send and returns true, meaning queued: the caller
// never waits for the platform thread, which may itself be waiting for a lock
// the caller holds, or for the caller's thread to stop.
//
// A true return means the caller must leave |user_data| to |reply|.  If a
// queued send then fails, |reply| is called with an empty message, which is
// also what Dart's side sends when no handler is set.  If teardown detaches
// the engine first, the send is dropped and |reply| is never called, since the
// plugin it belongs to may be gone; whatever |user_data| owns is leaked.
//
// Queued sends run in the order they were posted.  There is no limit on how
// many can be queued while the platform thread is busy, and a send made on the
// platform thread, or a response to a message, can overtake them.
bool FlutterDesktopMessengerSendWithReply(FlutterDesktopMessengerRef messenger,
                                          const char* channel,
                                          const uint8_t* message,
                                          const size_t message_size,
                                          const FlutterDesktopBinaryReply reply,
                                          void* user_data) {
  // A plugin's thread can call this after teardown has begun: the glib main
  // loop, for one, outlives the engine.  ~FlutterView detaches the engine
  // under this lock before it frees the engine state or the task runner, so
  // both are used only while holding it.
  FLUTTER_API_SYMBOL(FlutterEngine) flutter_engine = nullptr;
  {
    std::scoped_lock lock(messenger->GetMutex());
    const FlutterDesktopEngineState* engine = messenger->GetEngine();
    if (engine == nullptr || engine->platform_task_runner == nullptr) {
      return false;
    }
    if (!engine->platform_task_runner->IsThreadEqual(pthread_self())) {
      messenger->AddRef();
      std::shared_ptr<FlutterDesktopMessenger> keep(
          messenger, [](FlutterDesktopMessenger* m) { m->Release(); });
      // Posting only queues the task, so it cannot need the lock held here.
      asio::post(
          *engine->platform_task_runner->GetStrandContext(),
          [keep = std::move(keep), channel_copy = std::string(channel),
           data = std::vector<uint8_t>(message, message + message_size), reply,
           user_data]() {
            // Read now, not when posted: the engine may be detached since.
            FLUTTER_API_SYMBOL(FlutterEngine) attached = nullptr;
            {
              std::scoped_lock task_lock(keep->GetMutex());
              if (const auto* e = keep->GetEngine(); e != nullptr) {
                attached = e->flutter_engine;
              }
            }
            if (attached == nullptr) {
              return;
            }
            if (!SendToEngine(attached, channel_copy.c_str(), data.data(),
                              data.size(), reply, user_data)) {
              ihs::log::error("A queued message on {} could not be sent",
                              channel_copy);
              if (reply != nullptr && user_data != nullptr) {
                reply(nullptr, 0, user_data);
              }
            }
          });
      return true;
    }
    flutter_engine = engine->flutter_engine;
  }
  // Not under the lock: the engine may call back into the messenger.
  return SendToEngine(flutter_engine, channel, message, message_size, reply,
                      user_data);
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

// Every texture id comes from this counter, so none is handed out twice.  It
// starts above 32 bits to stay clear of GL texture names, which a
// |kFlutterDesktopGpuSurfaceTypeGlTexture2D| texture used to have for an id
// and still has for an alias (see gl_name_alias).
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

    const GLuint name = *static_cast<GLuint*>(descriptor->handle);

    // The id is not the GL name: the driver hands a name out again once its
    // texture is deleted, and a client that keeps state by id would then take
    // the new texture for the old one (plugins #350).
    const int64_t id = g_next_embedder_texture_id.fetch_add(1);

    texture_registrar->texture_registry[id] =
        std::make_unique<GL_TEXTURE_2D_DESC>();
    const auto& val = texture_registrar->texture_registry[id];
    val->name = static_cast<uint32_t>(name);
    val->width = static_cast<uint32_t>(descriptor->width);
    val->height = static_cast<uint32_t>(descriptor->height);
    val->release_callback = descriptor->release_callback;
    val->release_context = descriptor->release_context;
    val->target = GL_TEXTURE_2D;
    val->format = GL_RGBA8;

    IHS_TRACE("RegisterExternalTexture: {}, {} (GL name {})",
              fmt::ptr(texture_registrar->engine->flutter_engine), id, name);
    if (RegisterWithEngine(texture_registrar, lock, id)) {
      result = id;
      // A plugin written when the id was the GL name ignores the id returned
      // and shows, marks and unregisters the texture by name.  The engine
      // knows the texture by name as well, and the alias leads to this entry;
      // a name registered again goes to the newer texture, as it always did.
      // RegisterWithEngine releases the lock, so the entry may be gone again.
      if (name != 0 && texture_registrar->texture_registry.count(id) != 0) {
        texture_registrar->gl_name_alias[name] = id;
        if (!RegisterWithEngine(texture_registrar, lock, name)) {
          if (const auto alias = texture_registrar->gl_name_alias.find(name);
              alias != texture_registrar->gl_name_alias.end() &&
              alias->second == id) {
            texture_registrar->gl_name_alias.erase(alias);
          }
        }
      }
    } else {
      texture_registrar->texture_registry.erase(id);
    }
  }
  if (result < 0) {
    ihs::log::error("Failed to Register Texture");
  }
  return result;
}

void FlutterDesktopTextureRegistrarUnregisterExternalTexture(
    FlutterDesktopTextureRegistrarRef texture_registrar,
    const int64_t texture_id_or_name,
    void (*callback)(void* user_data),
    void* user_data) {
  std::unique_ptr<GL_TEXTURE_2D_DESC> removed;
  // A GL texture is known by its id and by its GL name (see gl_name_alias),
  // and may be unregistered by either.  |alias_name| is the name to forget,
  // or -1 for a texture that has none.
  int64_t texture_id = texture_id_or_name;
  int64_t alias_name = -1;
  {
    std::scoped_lock<std::mutex> lock(texture_registrar->texture_mutex);
    auto& aliases = texture_registrar->gl_name_alias;
    if (const auto alias = aliases.find(texture_id_or_name);
        alias != aliases.end()) {
      texture_id = alias->second;
      alias_name = alias->first;
      aliases.erase(alias);
    } else if (const auto it =
                   texture_registrar->texture_registry.find(texture_id);
               it != texture_registrar->texture_registry.end() && it->second) {
      // Only if the name still leads here: a later registration of the same
      // name owns the alias now.
      if (const auto alias = aliases.find(it->second->name);
          alias != aliases.end() && alias->second == texture_id) {
        alias_name = alias->first;
        aliases.erase(alias);
      }
    }
  }
  // On the platform thread (#959), and with texture_mutex released, which a
  // register running there may take.
  if (auto* state = texture_registrar->engine;
      state->platform_task_runner != nullptr) {
    state->platform_task_runner->RunSync([state, texture_id, alias_name]() {
      if (alias_name >= 0) {
        LibFlutterEngine->UnregisterExternalTexture(state->flutter_engine,
                                                    alias_name);
      }
      return LibFlutterEngine->UnregisterExternalTexture(state->flutter_engine,
                                                         texture_id);
    });
  } else {
    if (alias_name >= 0) {
      LibFlutterEngine->UnregisterExternalTexture(
          texture_registrar->engine->flutter_engine, alias_name);
    }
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
      const bool has_backend =
          texture_registrar->engine &&
          texture_registrar->engine->view_controller &&
          texture_registrar->engine->view_controller->view &&
          texture_registrar->engine->view_controller->view->GetBackend();
      // A caller that has the context current keeps it.
      const bool mine = TextureSpanIsMine(texture_registrar);
      if (has_backend && FlutterDesktopTextureMakeCurrent(texture_registrar)) {
        GLuint name = removed->name;
        glDeleteTextures(1, &name);
        if (!mine) {
          FlutterDesktopTextureClearCurrent(texture_registrar);
        }
      } else if (!texture_registrar->shutting_down.load(
                     std::memory_order_acquire)) {
        // At shutdown the texture goes with its context.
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
  bool timed_out = false;
  if (!TextureSpanEnterMake(texture_registrar, kTextureContextWait,
                            &timed_out)) {
    if (timed_out) {
      ihs::log::warn(
          "TextureMakeCurrent: another thread has held the texture context for "
          "{} ms",
          kTextureContextWait.count());
    }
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
