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

/* The exports LibFlutterEngine::Load requires and these tests never call.
 * The header is left out on purpose: only the names matter here. */

#include <stdlib.h>

#define UNUSED_EXPORT(name)                               \
  __attribute__((visibility("default"))) void name(void); \
  void name(void) {                                       \
    abort();                                              \
  }

UNUSED_EXPORT(FlutterEngineCreateAOTData)
UNUSED_EXPORT(FlutterEngineCollectAOTData)
UNUSED_EXPORT(FlutterEngineRun)
UNUSED_EXPORT(FlutterEngineShutdown)
UNUSED_EXPORT(FlutterEngineInitialize)
UNUSED_EXPORT(FlutterEngineDeinitialize)
UNUSED_EXPORT(FlutterEngineRunInitialized)
UNUSED_EXPORT(FlutterEngineSendWindowMetricsEvent)
UNUSED_EXPORT(FlutterEngineSendPointerEvent)
UNUSED_EXPORT(FlutterEngineSendKeyEvent)
UNUSED_EXPORT(FlutterEngineSendPlatformMessageResponse)
UNUSED_EXPORT(FlutterEngineMarkExternalTextureFrameAvailable)
UNUSED_EXPORT(FlutterEngineUpdateSemanticsEnabled)
UNUSED_EXPORT(FlutterEngineUpdateAccessibilityFeatures)
UNUSED_EXPORT(FlutterEngineDispatchSemanticsAction)
UNUSED_EXPORT(FlutterEngineOnVsync)
UNUSED_EXPORT(FlutterEngineReloadSystemFonts)
UNUSED_EXPORT(FlutterEngineTraceEventDurationBegin)
UNUSED_EXPORT(FlutterEngineTraceEventDurationEnd)
UNUSED_EXPORT(FlutterEngineTraceEventInstant)
UNUSED_EXPORT(FlutterEnginePostRenderThreadTask)
UNUSED_EXPORT(FlutterEngineRunTask)
UNUSED_EXPORT(FlutterEngineUpdateLocales)
UNUSED_EXPORT(FlutterEngineRunsAOTCompiledDartCode)
UNUSED_EXPORT(FlutterEnginePostDartObject)
UNUSED_EXPORT(FlutterEngineNotifyLowMemoryWarning)
UNUSED_EXPORT(FlutterEnginePostCallbackOnAllNativeThreads)
UNUSED_EXPORT(FlutterEngineNotifyDisplayUpdate)
UNUSED_EXPORT(FlutterEngineScheduleFrame)
UNUSED_EXPORT(FlutterEngineSetNextFrameCallback)
UNUSED_EXPORT(FlutterEngineGetCurrentTime)
UNUSED_EXPORT(FlutterEngineSendPlatformMessage)
UNUSED_EXPORT(FlutterPlatformMessageCreateResponseHandle)
UNUSED_EXPORT(FlutterPlatformMessageReleaseResponseHandle)
