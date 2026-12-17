// Copyright 2026 The Dawn & Tint Authors
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// 1. Redistributions of source code must retain the above copyright notice, this
//    list of conditions and the following disclaimer.
//
// 2. Redistributions in binary form must reproduce the above copyright notice,
//    this list of conditions and the following disclaimer in the documentation
//    and/or other materials provided with the distribution.
//
// 3. Neither the name of the copyright holder nor the names of its
//    contributors may be used to endorse or promote products derived from
//    this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
// DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
// FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
// DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
// SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
// CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
// OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include <media/NdkImageReader.h>

#include <chrono>
#include <memory>
#include <thread>

#include "dawn/native/DawnNative.h"
#include "src/dawn/tests/DawnTest.h"
#include "src/dawn/utils/WGPUHelpers.h"

namespace dawn {
namespace {

class SwapChainEGLTests : public DawnTest {
  protected:
    static constexpr int kSize = 64;

    // Check what EGL actually presented. A copy from the surface texture before Present()
    // would itself initialize the texture, masking a missing clear at presentation.
    void CheckFrame(AImageReader* reader, utils::RGBA8 expected) {
        AImage* raw = nullptr;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        media_status_t status;
        while ((status = AImageReader_acquireNextImage(reader, &raw)) ==
               AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE) {
            ASSERT_LT(std::chrono::steady_clock::now(), deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_EQ(status, AMEDIA_OK);
        ASSERT_NE(raw, nullptr);
        std::unique_ptr<AImage, decltype(&AImage_delete)> image(raw, AImage_delete);
        int32_t stride = 0;
        ASSERT_EQ(AImage_getPlaneRowStride(raw, 0, &stride), AMEDIA_OK);
        uint8_t* pixels = nullptr;
        int length = 0;
        ASSERT_EQ(AImage_getPlaneData(raw, 0, &pixels, &length), AMEDIA_OK);
        ASSERT_GE(stride, kSize * 4);
        ASSERT_GE(length, stride * (kSize - 1) + kSize * 4);
        // CompositeAlphaMode::Opaque leaves alpha up to the window system.
        for (int y = 0; y < kSize; ++y) {
            for (int x = 0; x < kSize; ++x) {
                const uint8_t* pixel = pixels + y * stride + x * 4;
                ASSERT_EQ(utils::RGBA8(pixel[0], pixel[1], pixel[2], 255), expected);
            }
        }
    }
};

TEST_P(SwapChainEGLTests, RecycledFramesStartCleared) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    AImageReader* rawReader = nullptr;
    ASSERT_EQ(AImageReader_new(kSize, kSize, AIMAGE_FORMAT_RGBA_8888, 2, &rawReader), AMEDIA_OK);
    std::unique_ptr<AImageReader, decltype(&AImageReader_delete)> reader(rawReader,
                                                                         AImageReader_delete);
    ANativeWindow* window = nullptr;
    ASSERT_EQ(AImageReader_getWindow(reader.get(), &window), AMEDIA_OK);
    wgpu::SurfaceSourceAndroidNativeWindow source;
    source.window = window;
    wgpu::SurfaceDescriptor desc;
    desc.nextInChain = &source;
    wgpu::Surface surface = GetInstance().CreateSurface(&desc);
    wgpu::SurfaceConfiguration config;
    config.device = device;
    // TextureBinding keeps this on the fallback path even with direct rendering enabled.
    config.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
    config.format = wgpu::TextureFormat::RGBA8Unorm;
    config.alphaMode = wgpu::CompositeAlphaMode::Opaque;
    config.width = kSize;
    config.height = kSize;
    surface.Configure(&config);
    const auto textureBytes = [&] {
        return native::ComputeEstimatedMemoryUsageInfo(device.Get()).texturesUsage;
    };
    const auto baseline = textureBytes();

    // Fill both slots, then cycle back to each without storing any color.
    enum class Frame { Red, Green, Untouched, Discarded };
    wgpu::Texture previous;
    for (Frame frame : {Frame::Red, Frame::Green, Frame::Untouched, Frame::Discarded, Frame::Red}) {
        SCOPED_TRACE(static_cast<int>(frame));
        wgpu::SurfaceTexture current;
        surface.GetCurrentTexture(&current);
        ASSERT_EQ(current.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);
        ASSERT_NE(current.texture.Get(), previous.Get());
        previous = current.texture;
        if (frame != Frame::Untouched) {
            utils::ComboRenderPassDescriptor pass({current.texture.CreateView()});
            auto& color = pass.cColorAttachments[0];
            color.loadOp = wgpu::LoadOp::Clear;
            color.clearValue =
                frame == Frame::Red ? wgpu::Color{1, 0, 0, 1} : wgpu::Color{0, 1, 0, 1};
            color.storeOp =
                frame == Frame::Discarded ? wgpu::StoreOp::Discard : wgpu::StoreOp::Store;
            auto encoder = device.CreateCommandEncoder();
            encoder.BeginRenderPass(&pass).End();
            auto commands = encoder.Finish();
            queue.Submit(1, &commands);
        }
        ASSERT_EQ(surface.Present(), wgpu::Status::Success);
        const auto expected = frame == Frame::Red     ? utils::RGBA8::kRed
                              : frame == Frame::Green ? utils::RGBA8::kGreen
                                                      : utils::RGBA8(0, 0, 0, 255);
        ASSERT_NO_FATAL_FAILURE(CheckFrame(reader.get(), expected));
    }
    EXPECT_EQ(textureBytes(), baseline + 2 * kSize * kSize * 4);
    surface.Unconfigure();
    EXPECT_EQ(textureBytes(), baseline);

    // Keep references to both presented and unpresented frames across unconfigure.
    surface.Configure(&config);
    wgpu::SurfaceTexture first;
    surface.GetCurrentTexture(&first);
    ASSERT_EQ(first.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);
    ASSERT_EQ(surface.Present(), wgpu::Status::Success);
    ASSERT_NO_FATAL_FAILURE(CheckFrame(reader.get(), utils::RGBA8(0, 0, 0, 255)));
    wgpu::SurfaceTexture next;
    surface.GetCurrentTexture(&next);
    ASSERT_EQ(next.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);
    surface.Unconfigure();
    EXPECT_EQ(textureBytes(), baseline);
}

DAWN_INSTANTIATE_TEST(SwapChainEGLTests, OpenGLESBackend(), OpenGLESBackend({"gl_defer"}));

}  // anonymous namespace
}  // namespace dawn
