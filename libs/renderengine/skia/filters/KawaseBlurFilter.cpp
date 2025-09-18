/*
 * Copyright 2021 The Android Open Source Project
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

#define ATRACE_TAG ATRACE_TAG_GRAPHICS

#include "KawaseBlurFilter.h"
#include <SkAlphaType.h>
#include <SkBlendMode.h>
#include <SkCanvas.h>
#include <SkImageInfo.h>
#include <SkPaint.h>
#include <SkRRect.h>
#include <SkRuntimeEffect.h>
#include <SkShader.h>
#include <SkSize.h>
#include <SkString.h>
#include <SkSurface.h>
#include <SkTileMode.h>
#include <common/trace.h>
#include <include/gpu/GpuTypes.h>
#include <include/gpu/ganesh/SkSurfaceGanesh.h>
#include <log/log.h>

namespace android {
namespace renderengine {
namespace skia {

KawaseBlurFilter::KawaseBlurFilter(): BlurFilter() {
    SkString blurString(
        "uniform shader child;"
        "uniform float in_blurOffset;"

        "half4 main(float2 xy) {"
            "half4 c = child.eval(xy);"
            "c += child.eval(xy + float2(+in_blurOffset, +in_blurOffset));"
            "c += child.eval(xy + float2(+in_blurOffset, -in_blurOffset));"
            "c += child.eval(xy + float2(-in_blurOffset, -in_blurOffset));"
            "c += child.eval(xy + float2(-in_blurOffset, +in_blurOffset));"
            "return half4(c.rgb * 0.2, 1.0);"
        "}");

    auto [blurEffect, error] = SkRuntimeEffect::MakeForShader(blurString);
    if (!blurEffect) {
        LOG_ALWAYS_FATAL("RuntimeShader error: %s", error.c_str());
    }
    mBlurEffect = std::move(blurEffect);
}

// Draws the given runtime shader on a GPU (Ganesh) surface and returns the result as an
// SkImage.
static sk_sp<SkImage> makeImage(SkSurface* surface, SkRuntimeShaderBuilder* builder) {
    sk_sp<SkShader> shader = builder->makeShader(nullptr);
    if (!shader) {
        return nullptr;
    }
    SkPaint paint;
    paint.setShader(std::move(shader));
    paint.setBlendMode(SkBlendMode::kSrc);
    surface->getCanvas()->drawPaint(paint);
    return surface->makeTemporaryImage();
}

sk_sp<SkImage> KawaseBlurFilter::generate(SkiaGpuContext* context, const uint32_t blurRadius,
                                          const sk_sp<SkImage> input,
                                          const SkRect& blurRect) const {
    LOG_ALWAYS_FATAL_IF(context == nullptr, "%s: Needs GPU context", __func__);
    LOG_ALWAYS_FATAL_IF(input == nullptr, "%s: Invalid input image", __func__);

    if (blurRadius == 0) {
        return input;
    }

    constexpr float kMeltInputScale = 0.5f;
    constexpr float kMeltStrengthScale = 1.0f;
    constexpr uint32_t kMeltMaxPasses = 8;
    constexpr uint32_t kMeltMinPasses = 4;

    float tmpRadius = (float)blurRadius * kMeltStrengthScale;
    constexpr float kLowRadiusThreshold = 8.0f;
    float adaptiveScale = (blurRadius < kLowRadiusThreshold) ? 1.0f : kMeltInputScale;
    uint32_t numberOfPasses = std::min(kMeltMaxPasses, (uint32_t)ceil(tmpRadius / 2.0f));
    numberOfPasses = std::max(kMeltMinPasses, numberOfPasses);

    float radiusByPasses = tmpRadius / (float)numberOfPasses;

    // create blur surface with the bit depth and colorspace of the original surface
    SkImageInfo scaledInfo = input->imageInfo().makeWH(std::ceil(blurRect.width() * kMeltInputScale),
                                                       std::ceil(blurRect.height() * adaptiveScale));
    SkMatrix blurMatrix = SkMatrix::Translate(-blurRect.fLeft, -blurRect.fTop);
    blurMatrix.postScale(adaptiveScale, adaptiveScale);

    // start by downscaling and doing the first blur pass
    SkSamplingOptions linear(SkFilterMode::kLinear, SkMipmapMode::kNone);
    SkRuntimeShaderBuilder blurBuilder(mBlurEffect);
    blurBuilder.child("child") =
            input->makeShader(SkTileMode::kClamp, SkTileMode::kClamp, linear, blurMatrix);
    blurBuilder.uniform("in_blurOffset") = radiusByPasses * adaptiveScale;

    sk_sp<SkSurface> surface = context->createRenderTarget(scaledInfo);
    LOG_ALWAYS_FATAL_IF(!surface, "%s: Failed to create surface for blurring!", __func__);
    sk_sp<SkImage> tmpBlur = makeImage(surface.get(), &blurBuilder);

    // And now we'll build our chain of scaled blur stages. If there is more than one pass,
    // create a second surface and ping pong between them.
    sk_sp<SkSurface> surfaceTwo;
    if (numberOfPasses <= 1) {
        LOG_ALWAYS_FATAL_IF(tmpBlur == nullptr, "%s: tmpBlur is null", __func__);
    } else {
        surfaceTwo = surface->makeSurface(scaledInfo);
        LOG_ALWAYS_FATAL_IF(!surfaceTwo, "%s: Failed to create second blur surface!", __func__);

	for (int i = 1; i < numberOfPasses; i++) {  // Explicit int for i
            LOG_ALWAYS_FATAL_IF(tmpBlur == nullptr, "%s: tmpBlur is null for pass %d", __func__, i);
            blurBuilder.child("child") =
                    tmpBlur->makeShader(SkTileMode::kClamp, SkTileMode::kClamp, linear);
            blurBuilder.uniform("in_blurOffset") = (float) i * radiusByPasses * adaptiveScale;  // Use adaptiveScale if applying Patch 2
            tmpBlur = makeImage(surfaceTwo.get(), &blurBuilder);
            using std::swap;
            swap(surface, surfaceTwo);
        }
    }

    if (kMeltInputScale != 1.0f) {
        SkRect fullRect = SkRect::MakeWH(blurRect.width(), blurRect.height());
        SkImageInfo fullInfo = input->imageInfo().makeWH(fullRect.width(), fullRect.height());
        sk_sp<SkSurface> fullSurface = context->createRenderTarget(fullInfo);
        LOG_ALWAYS_FATAL_IF(!fullSurface, "%s: Failed to create full-res surface!", __func__);

        // Upscale with linear filtering
        SkMatrix upscaleMatrix;
        upscaleMatrix.setScale(1.0f / kMeltInputScale, 1.0f / kMeltInputScale);
        // Adjust origin to center the upscale (avoids offset shifts)
        upscaleMatrix.postTranslate(-blurRect.centerX() * (1.0f - 1.0f / kMeltInputScale),
                                    -blurRect.centerY() * (1.0f - 1.0f / kMeltInputScale));

        SkSamplingOptions upscaleSampling(SkFilterMode::kLinear, SkMipmapMode::kNone);
        SkPaint upscalePaint;
        upscalePaint.setShader(tmpBlur->makeShader(SkTileMode::kClamp, SkTileMode::kClamp,
                                                   upscaleSampling, upscaleMatrix));
        upscalePaint.setBlendMode(SkBlendMode::kSrc);
        fullSurface->getCanvas()->drawRect(fullRect, upscalePaint);

        tmpBlur = fullSurface->makeImageSnapshot();
        LOG_ALWAYS_FATAL_IF(!tmpBlur, "%s: Failed to upscale blur result!", __func__);
    }
    return tmpBlur;
}

} // namespace skia
} // namespace renderengine
} // namespace android
