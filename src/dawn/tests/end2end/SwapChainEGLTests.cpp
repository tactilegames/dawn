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
#include <vector>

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

    // An EGL window surface whose presented frames CheckFrame() reads back.
    struct Window {
        std::unique_ptr<AImageReader, decltype(&AImageReader_delete)> reader{nullptr,
                                                                             AImageReader_delete};
        wgpu::Surface surface;
    };

    void CreateWindow(Window* result) {
        AImageReader* rawReader = nullptr;
        ASSERT_EQ(AImageReader_new(kSize, kSize, AIMAGE_FORMAT_RGBA_8888, 2, &rawReader),
                  AMEDIA_OK);
        result->reader.reset(rawReader);
        ANativeWindow* window = nullptr;
        ASSERT_EQ(AImageReader_getWindow(rawReader, &window), AMEDIA_OK);
        wgpu::SurfaceSourceAndroidNativeWindow source;
        source.window = window;
        wgpu::SurfaceDescriptor desc;
        desc.nextInChain = &source;
        result->surface = GetInstance().CreateSurface(&desc);
    }

    // TextureBinding keeps frames on the fallback path even with direct rendering enabled.
    wgpu::SurfaceConfiguration FallbackConfig(const wgpu::Device& target, uint32_t size = kSize) {
        wgpu::SurfaceConfiguration config;
        config.device = target;
        config.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
        config.format = wgpu::TextureFormat::RGBA8Unorm;
        config.alphaMode = wgpu::CompositeAlphaMode::Opaque;
        config.width = size;
        config.height = size;
        return config;
    }

    wgpu::CommandBuffer ClearFrame(const wgpu::Device& target,
                                   const wgpu::Texture& frame,
                                   wgpu::Color color) {
        utils::ComboRenderPassDescriptor pass({frame.CreateView()});
        pass.cColorAttachments[0].loadOp = wgpu::LoadOp::Clear;
        pass.cColorAttachments[0].clearValue = color;
        wgpu::CommandEncoder encoder = target.CreateCommandEncoder();
        encoder.BeginRenderPass(&pass).End();
        return encoder.Finish();
    }

    void QueueDeferredWorkgroupError(const wgpu::Device& target) {
        wgpu::ShaderModule mod = utils::CreateShaderModule(target, R"(
            override kX : u32 = 1u;
            @compute @workgroup_size(kX, 1, 1)
            fn main() {}
        )");
        wgpu::ConstantEntry ce;
        ce.key = "kX";
        ce.value = 999999.0;
        wgpu::ComputePipelineDescriptor cpd;
        cpd.compute.module = mod;
        cpd.compute.entryPoint = "main";
        cpd.compute.constantCount = 1;
        cpd.compute.constants = &ce;
        target.CreateComputePipeline(&cpd);
    }

    void PresentColor(const wgpu::Device& target,
                      Window* window,
                      wgpu::Color color,
                      utils::RGBA8 expected) {
        wgpu::SurfaceTexture frame;
        window->surface.GetCurrentTexture(&frame);
        ASSERT_EQ(frame.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);
        wgpu::CommandBuffer commands = ClearFrame(target, frame.texture, color);
        target.GetQueue().Submit(1, &commands);
        ASSERT_EQ(window->surface.Present(), wgpu::Status::Success);
        ASSERT_NO_FATAL_FAILURE(CheckFrame(window->reader.get(), expected));
    }

    uint64_t TextureBytes() {
        return native::ComputeEstimatedMemoryUsageInfo(device.Get()).texturesUsage;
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

// A reconfiguration retires the previous fallback frames without waiting for another frame, and
// an acquired frame does not survive it.
TEST_P(SwapChainEGLTests, ReconfigureRetiresFallbackFramesWhileIdle) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    Window window;
    ASSERT_NO_FATAL_FAILURE(CreateWindow(&window));
    wgpu::SurfaceConfiguration config = FallbackConfig(device);
    window.surface.Configure(&config);
    const uint64_t baseline = TextureBytes();
    ASSERT_NO_FATAL_FAILURE(PresentColor(device, &window, {1, 0, 0, 1}, utils::RGBA8::kRed));
    ASSERT_NO_FATAL_FAILURE(PresentColor(device, &window, {0, 1, 0, 1}, utils::RGBA8::kGreen));

    wgpu::SurfaceTexture held;
    window.surface.GetCurrentTexture(&held);
    ASSERT_EQ(held.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);
    wgpu::SurfaceConfiguration smaller = FallbackConfig(device, kSize / 2);
    window.surface.Configure(&smaller);
    EXPECT_EQ(TextureBytes(), baseline);

    wgpu::CommandBuffer stale = ClearFrame(device, held.texture, {1, 1, 0, 1});
    ASSERT_DEVICE_ERROR(queue.Submit(1, &stale));
    wgpu::SurfaceTexture next;
    window.surface.GetCurrentTexture(&next);
    ASSERT_EQ(next.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);
    EXPECT_NE(next.texture.Get(), held.texture.Get());
    EXPECT_EQ(next.texture.GetWidth(), kSize / 2u);
    wgpu::CommandBuffer commands = ClearFrame(device, next.texture, {0, 0, 1, 1});
    queue.Submit(1, &commands);
    ASSERT_EQ(window.surface.Present(), wgpu::Status::Success);
    ASSERT_NO_FATAL_FAILURE(CheckFrame(window.reader.get(), utils::RGBA8::kBlue));
    EXPECT_EQ(TextureBytes(), baseline + (kSize / 2) * (kSize / 2) * 4);
    window.surface.Unconfigure();
    EXPECT_EQ(TextureBytes(), baseline);
}

DAWN_INSTANTIATE_TEST(SwapChainEGLTests, OpenGLESBackend(), OpenGLESBackend({"gl_defer"}));

class SwapChainEGLDeferredTests : public SwapChainEGLTests {};

// Destroy with the third frame still acquired. The queued upload must precede deletion of
// the first slot, even without an intervening Submit, Present or Unconfigure.
TEST_P(SwapChainEGLDeferredTests, DestroyDeviceWithPendingRecycledUpload) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    Window window;
    ASSERT_NO_FATAL_FAILURE(CreateWindow(&window));
    wgpu::SurfaceConfiguration config = FallbackConfig(device);
    config.usage |= wgpu::TextureUsage::CopyDst;
    window.surface.Configure(&config);
    ASSERT_NO_FATAL_FAILURE(PresentColor(device, &window, {1, 0, 0, 1}, utils::RGBA8::kRed));
    ASSERT_NO_FATAL_FAILURE(PresentColor(device, &window, {0, 1, 0, 1}, utils::RGBA8::kGreen));

    wgpu::SurfaceTexture frame;
    window.surface.GetCurrentTexture(&frame);
    ASSERT_EQ(frame.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);
    wgpu::TexelCopyTextureInfo dst;
    dst.texture = frame.texture;
    wgpu::TexelCopyBufferLayout layout;
    layout.bytesPerRow = kSize * 4;
    wgpu::Extent3D extent = {kSize, kSize, 1};
    std::vector<uint8_t> pixels(kSize * kSize * 4);
    queue.WriteTexture(&dst, pixels.data(), pixels.size(), &layout, &extent);
    DestroyDevice();
}

// A dropped deferred full WriteTexture upload on a recycled fallback frame must not mark the
// frame initialized and expose pixels from two frames earlier.
TEST_P(SwapChainEGLDeferredTests, DroppedDeferredWriteTextureStillClearsRecycledFrame) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    Window window;
    ASSERT_NO_FATAL_FAILURE(CreateWindow(&window));
    wgpu::SurfaceConfiguration config = FallbackConfig(device);
    config.usage |= wgpu::TextureUsage::CopyDst;
    window.surface.Configure(&config);
    ASSERT_NO_FATAL_FAILURE(PresentColor(device, &window, {1, 0, 0, 1}, utils::RGBA8::kRed));
    ASSERT_NO_FATAL_FAILURE(PresentColor(device, &window, {0, 1, 0, 1}, utils::RGBA8::kGreen));

    wgpu::SurfaceTexture frame;
    window.surface.GetCurrentTexture(&frame);
    ASSERT_EQ(frame.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);
    std::vector<uint8_t> blue(kSize * kSize * 4, 0);
    for (size_t i = 0; i < blue.size(); i += 4) {
        blue[i + 2] = 255;
        blue[i + 3] = 255;
    }
    wgpu::TexelCopyTextureInfo dst;
    dst.texture = frame.texture;
    wgpu::TexelCopyBufferLayout layout;
    layout.bytesPerRow = kSize * 4;
    layout.rowsPerImage = kSize;
    wgpu::Extent3D extent = {kSize, kSize, 1};

    ASSERT_DEVICE_ERROR([&] {
        QueueDeferredWorkgroupError(device);
        queue.WriteTexture(&dst, blue.data(), blue.size(), &layout, &extent);
        queue.Submit(0, nullptr);
    }());
    ASSERT_EQ(window.surface.Present(), wgpu::Status::Success);
    ASSERT_NO_FATAL_FAILURE(CheckFrame(window.reader.get(), utils::RGBA8(0, 0, 0, 255)));
    window.surface.Unconfigure();
}

// If an earlier deferred error drops fallback storage creation before Present(), the failed
// present clears the uncreated slot so subsequent frames on the live device succeed.
TEST_P(SwapChainEGLDeferredTests, DroppedFallbackCreationRecoversOnSubsequentFrames) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    Window window;
    ASSERT_NO_FATAL_FAILURE(CreateWindow(&window));
    wgpu::SurfaceConfiguration config = FallbackConfig(device);
    window.surface.Configure(&config);
    const uint64_t baseline = TextureBytes();

    ASSERT_DEVICE_ERROR([&] {
        QueueDeferredWorkgroupError(device);
        wgpu::SurfaceTexture dropped;
        window.surface.GetCurrentTexture(&dropped);
        ASSERT_EQ(dropped.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);
        window.surface.Present();
    }());

    ASSERT_NO_FATAL_FAILURE(PresentColor(device, &window, {0, 1, 0, 1}, utils::RGBA8::kGreen));
    ASSERT_NO_FATAL_FAILURE(PresentColor(device, &window, {0, 0, 1, 1}, utils::RGBA8::kBlue));
    window.surface.Unconfigure();
    EXPECT_EQ(TextureBytes(), baseline);
}

// Once a failed Submit drops deferred fallback storage creation, the held alias rejects further
// writes/submits via validation and a repeat GetCurrentTexture() reacquires a live frame.
TEST_P(SwapChainEGLDeferredTests, DroppedFallbackCreationRejectsStaleUsesAndReacquires) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    Window window;
    ASSERT_NO_FATAL_FAILURE(CreateWindow(&window));
    wgpu::SurfaceConfiguration config = FallbackConfig(device);
    config.usage |= wgpu::TextureUsage::CopyDst;
    window.surface.Configure(&config);

    wgpu::SurfaceTexture dropped;
    ASSERT_DEVICE_ERROR([&] {
        QueueDeferredWorkgroupError(device);
        window.surface.GetCurrentTexture(&dropped);
        ASSERT_EQ(dropped.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);
        queue.Submit(0, nullptr);
    }());

    std::vector<uint8_t> blue(kSize * kSize * 4, 255);
    wgpu::TexelCopyTextureInfo dst;
    dst.texture = dropped.texture;
    wgpu::TexelCopyBufferLayout layout;
    layout.bytesPerRow = kSize * 4;
    layout.rowsPerImage = kSize;
    wgpu::Extent3D extent = {kSize, kSize, 1};
    ASSERT_DEVICE_ERROR(queue.WriteTexture(&dst, blue.data(), blue.size(), &layout, &extent));

    wgpu::CommandEncoder encoder = device.CreateCommandEncoder();
    wgpu::RenderPassColorAttachment attachment;
    attachment.view = dropped.texture.CreateView();
    attachment.loadOp = wgpu::LoadOp::Clear;
    attachment.storeOp = wgpu::StoreOp::Store;
    attachment.clearValue = {1, 0, 0, 1};
    wgpu::RenderPassDescriptor passDesc;
    passDesc.colorAttachmentCount = 1;
    passDesc.colorAttachments = &attachment;
    encoder.BeginRenderPass(&passDesc).End();
    wgpu::CommandBuffer commands = encoder.Finish();
    ASSERT_DEVICE_ERROR(queue.Submit(1, &commands));

    ASSERT_NO_FATAL_FAILURE(PresentColor(device, &window, {0, 1, 0, 1}, utils::RGBA8::kGreen));
    window.surface.Unconfigure();
}

// After a failed Configure() targeting another device leaves the original swapchain attached,
// deferred errors flushed by Present() remain attributed to the original owning device.
TEST_P(SwapChainEGLDeferredTests, FailedDeviceSwitchKeepsPresentErrorOnOriginalDevice) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    Window window;
    ASSERT_NO_FATAL_FAILURE(CreateWindow(&window));
    wgpu::SurfaceConfiguration config = FallbackConfig(device);
    window.surface.Configure(&config);
    wgpu::SurfaceTexture frame;
    window.surface.GetCurrentTexture(&frame);
    ASSERT_EQ(frame.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);

    wgpu::Device other = CreateDevice();
    wgpu::SurfaceConfiguration invalid = FallbackConfig(other, 0);
    ASSERT_DEVICE_ERROR_ON(other, window.surface.Configure(&invalid));
    wgpu::SurfaceTexture retained;
    window.surface.GetCurrentTexture(&retained);
    ASSERT_EQ(retained.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);
    EXPECT_EQ(retained.texture.Get(), frame.texture.Get());

    // In gl_defer, pipeline compilation is deferred until Present() flushes pending GL commands.
    QueueDeferredWorkgroupError(device);
    ASSERT_DEVICE_ERROR_ON(device, window.surface.Present());
    window.surface.Unconfigure();
}

DAWN_INSTANTIATE_TEST(SwapChainEGLDeferredTests, OpenGLESBackend({"gl_defer"}));

#if defined(DAWN_ENABLE_ERROR_INJECTION)

// Deferred GL work, including the nonzero clear of new fallback storage, runs when a
// reconfiguration retires that storage.
class SwapChainEGLDeferredFailureTests : public SwapChainEGLTests {};

// A backend error while a same-device reconfiguration retires an acquired, unpresented frame
// is reported to that device, and the surface can then be configured on another device.
TEST_P(SwapChainEGLDeferredFailureTests, FailedReconfigureLeavesSurfaceRecoverable) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    Window window;
    ASSERT_NO_FATAL_FAILURE(CreateWindow(&window));
    wgpu::SurfaceConfiguration config = FallbackConfig(device);
    window.surface.Configure(&config);
    wgpu::SurfaceTexture held;
    window.surface.GetCurrentTexture(&held);
    ASSERT_EQ(held.status, wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal);

    native::EnableErrorInjector();
    native::InjectErrorAt(0u);
    EXPECT_DEVICE_LOSS_ON(device, window.surface.Configure(&config));
    EXPECT_GE(native::AcquireErrorInjectorCallCount(), 1u);
    native::DisableErrorInjector();

    wgpu::SurfaceTexture afterFailure;
    window.surface.GetCurrentTexture(&afterFailure);
    EXPECT_NE(afterFailure.texture.Get(), held.texture.Get());
    window.surface.Present();

    wgpu::Device other = CreateDevice();
    wgpu::SurfaceConfiguration replacement = FallbackConfig(other);
    window.surface.Configure(&replacement);
    ASSERT_NO_FATAL_FAILURE(PresentColor(other, &window, {0, 1, 0, 1}, utils::RGBA8::kGreen));
    window.surface.Unconfigure();
}

DAWN_INSTANTIATE_TEST(SwapChainEGLDeferredFailureTests,
                      OpenGLESBackend({"gl_defer",
                                       "nonzero_clear_resources_on_creation_for_testing"}));

#endif  // defined(DAWN_ENABLE_ERROR_INJECTION)

}  // anonymous namespace
}  // namespace dawn
