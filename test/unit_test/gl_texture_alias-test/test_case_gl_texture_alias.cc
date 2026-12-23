// Copyright 2026 Toyota Connected North America
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cstdint>
#include <memory>
#include <vector>

#include <gtest/gtest.h>

#include "flutter_desktop_engine_state.h"
#include "flutter_desktop_texture_registrar.h"
#include "libflutter_engine.h"

namespace {

// The ids the fake engine below was asked to register and unregister.
std::vector<int64_t> g_registered;
std::vector<int64_t> g_unregistered;

}  // namespace

extern "C" {

FLUTTER_EXPORT FlutterEngineResult FlutterEngineRegisterExternalTexture(
    FLUTTER_API_SYMBOL(FlutterEngine) /* engine */,
    int64_t texture_identifier) {
  g_registered.push_back(texture_identifier);
  return kSuccess;
}

FLUTTER_EXPORT FlutterEngineResult FlutterEngineUnregisterExternalTexture(
    FLUTTER_API_SYMBOL(FlutterEngine) /* engine */,
    int64_t texture_identifier) {
  g_unregistered.push_back(texture_identifier);
  return kSuccess;
}

}  // extern "C"

namespace {

constexpr int64_t kId = (1LL << 48) + 5;
constexpr uint32_t kName = 7;

// A registrar holding one plugin-owned GL texture, as a registration of
// |kFlutterDesktopGpuSurfaceTypeGlTexture2D| leaves it.
std::unique_ptr<FlutterDesktopTextureRegistrar> RegistrarWithOneTexture() {
  auto registrar = std::make_unique<FlutterDesktopTextureRegistrar>();
  auto desc = std::make_unique<GL_TEXTURE_2D_DESC>();
  desc->name = kName;
  desc->target = GL_TEXTURE_2D;
  desc->width = 640;
  desc->height = 360;
  registrar->texture_registry[kId] = std::move(desc);
  registrar->gl_name_alias[kName] = kId;
  return registrar;
}

TEST(GlTextureAlias, TheIdReachesTheTexture) {
  const auto registrar = RegistrarWithOneTexture();
  FlutterOpenGLTexture out{};
  ASSERT_TRUE(
      PopulateExternalGlTextureFrame(registrar.get(), kId, 640, 360, &out));
  EXPECT_EQ(out.name, kName);
  EXPECT_EQ(out.width, 640U);
  EXPECT_EQ(out.height, 360U);
  EXPECT_FALSE(registrar->gl_name_alias_warned.load());
}

TEST(GlTextureAlias, TheGlNameReachesTheSameTexture) {
  const auto registrar = RegistrarWithOneTexture();
  FlutterOpenGLTexture out{};
  ASSERT_TRUE(
      PopulateExternalGlTextureFrame(registrar.get(), kName, 640, 360, &out));
  EXPECT_EQ(out.name, kName);
  EXPECT_TRUE(registrar->gl_name_alias_warned.load());
}

TEST(GlTextureAlias, ANameWithNoAliasReachesNothing) {
  const auto registrar = RegistrarWithOneTexture();
  FlutterOpenGLTexture out{};
  EXPECT_FALSE(PopulateExternalGlTextureFrame(registrar.get(), kName + 1, 640,
                                              360, &out));
}

TEST(GlTextureAlias, AnAliasWhoseTextureIsGoneReachesNothing) {
  const auto registrar = RegistrarWithOneTexture();
  registrar->texture_registry.erase(kId);
  FlutterOpenGLTexture out{};
  EXPECT_FALSE(
      PopulateExternalGlTextureFrame(registrar.get(), kName, 640, 360, &out));
}

// A plugin's GL texture, registered the way a plugin does.  With no platform
// task runner the registrar calls the engine on the calling thread.
class GlTextureRegistration : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(LibFlutterEngine::Load());
    g_registered.clear();
    g_unregistered.clear();
    state_.flutter_engine = engine_;
    state_.texture_registrar =
        std::make_unique<FlutterDesktopTextureRegistrar>();
    state_.texture_registrar->engine = &state_;
  }

  int64_t Register(GLuint* name) {
    descriptor_.struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor);
    descriptor_.handle = name;
    descriptor_.width = 640;
    descriptor_.height = 360;
    FlutterDesktopTextureInfo info{};
    info.type = kFlutterDesktopGpuSurfaceTexture;
    info.gpu_surface_config.type = kFlutterDesktopGpuSurfaceTypeGlTexture2D;
    info.gpu_surface_config.callback =
        [](size_t, size_t,
           void* user_data) -> const FlutterDesktopGpuSurfaceDescriptor* {
      return static_cast<const FlutterDesktopGpuSurfaceDescriptor*>(user_data);
    };
    info.gpu_surface_config.user_data = &descriptor_;
    return FlutterDesktopTextureRegistrarRegisterExternalTexture(registrar(),
                                                                 &info);
  }

  void Unregister(int64_t id_or_name) {
    FlutterDesktopTextureRegistrarUnregisterExternalTexture(
        registrar(), id_or_name, nullptr, nullptr);
  }

  bool Resolves(int64_t id_or_name) {
    FlutterOpenGLTexture out{};
    return PopulateExternalGlTextureFrame(registrar(), id_or_name, 640, 360,
                                          &out);
  }

  FlutterDesktopTextureRegistrar* registrar() {
    return state_.texture_registrar.get();
  }

  int dummy_ = 0;
  FlutterEngine engine_ = reinterpret_cast<FlutterEngine>(&dummy_);
  FlutterDesktopEngineState state_;
  FlutterDesktopGpuSurfaceDescriptor descriptor_{};
};

TEST_F(GlTextureRegistration, TheIdIsNotTheGlName) {
  GLuint name = 7;
  const int64_t id = Register(&name);
  EXPECT_GT(id, int64_t{UINT32_MAX});
  // The engine knows the texture by both.
  EXPECT_EQ(g_registered, (std::vector<int64_t>{id, 7}));
  EXPECT_TRUE(Resolves(id));
  EXPECT_TRUE(Resolves(7));
}

TEST_F(GlTextureRegistration, ANameUsedAgainGetsANewId) {
  GLuint name = 7;
  const int64_t first = Register(&name);
  Unregister(first);
  const int64_t second = Register(&name);
  EXPECT_GT(second, int64_t{UINT32_MAX});
  EXPECT_NE(first, second);
  EXPECT_FALSE(Resolves(first));
  EXPECT_TRUE(Resolves(second));
}

TEST_F(GlTextureRegistration, UnregisteringByIdForgetsTheName) {
  GLuint name = 7;
  const int64_t id = Register(&name);
  Unregister(id);
  EXPECT_EQ(g_unregistered, (std::vector<int64_t>{7, id}));
  EXPECT_FALSE(Resolves(id));
  EXPECT_FALSE(Resolves(7));
  EXPECT_TRUE(registrar()->texture_registry.empty());
  EXPECT_TRUE(registrar()->gl_name_alias.empty());
}

TEST_F(GlTextureRegistration, UnregisteringByNameForgetsTheId) {
  GLuint name = 7;
  const int64_t id = Register(&name);
  Unregister(7);
  EXPECT_EQ(g_unregistered, (std::vector<int64_t>{7, id}));
  EXPECT_FALSE(Resolves(id));
  EXPECT_FALSE(Resolves(7));
  EXPECT_TRUE(registrar()->texture_registry.empty());
  EXPECT_TRUE(registrar()->gl_name_alias.empty());
}

TEST_F(GlTextureRegistration, ANameRegisteredTwiceLeadsToTheNewerTexture) {
  GLuint name = 7;
  const int64_t first = Register(&name);
  const int64_t second = Register(&name);
  ASSERT_NE(first, second);
  // Unregistering the older one leaves the name with the newer.
  Unregister(first);
  EXPECT_EQ(g_unregistered, (std::vector<int64_t>{first}));
  EXPECT_TRUE(Resolves(7));
  EXPECT_TRUE(Resolves(second));
  Unregister(7);
  EXPECT_FALSE(Resolves(second));
  EXPECT_TRUE(registrar()->texture_registry.empty());
}

TEST_F(GlTextureRegistration, TwoTexturesKeepTheirOwnNames) {
  GLuint a = 7;
  GLuint b = 8;
  const int64_t id_a = Register(&a);
  const int64_t id_b = Register(&b);
  Unregister(id_a);
  EXPECT_FALSE(Resolves(7));
  EXPECT_TRUE(Resolves(8));
  EXPECT_TRUE(Resolves(id_b));
}

}  // namespace
