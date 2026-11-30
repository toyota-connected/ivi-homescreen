/*
 * Copyright 2022 Toyota Connected North America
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

#include <cstdint>

// #############################################################################
//  General
// #############################################################################

typedef uint32_t COMP_SURF_API_VERSION_T();

typedef struct CompSurf_Context COMP_SURF_API_CONTEXT_T;

typedef const void* (*LoaderFunction)(void* userdata, const char* procname);

typedef void COMP_SURF_API_LOAD_FUNCTIONS(void*, LoaderFunction);

typedef COMP_SURF_API_CONTEXT_T* COMP_SURF_API_INITIALIZE_T(
    const char* accessToken,
    int width,
    int height,
    void* nativeWindow,
    const char* assetsPath,
    const char* cachePath,
    const char* miscPath);

typedef void COMP_SURF_API_DE_INITIALIZE_T(COMP_SURF_API_CONTEXT_T* ctx);

typedef void COMP_SURF_API_DRAW_FRAME_T(COMP_SURF_API_CONTEXT_T* ctx,
                                        uint32_t time);

typedef void COMP_SURF_API_RUN_TASK_T(COMP_SURF_API_CONTEXT_T* ctx);

typedef void COMP_SURF_API_RESIZE_T(COMP_SURF_API_CONTEXT_T* ctx,
                                    int width,
                                    int height);
