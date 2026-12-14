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

#include <vector>

#include "src/dawn/tests/DawnTest.h"
#include "src/dawn/utils/ComboRenderPipelineDescriptor.h"
#include "src/dawn/utils/WGPUHelpers.h"

namespace dawn {
namespace {

// Regression tests for crbug.com/576671933 and crbug.com/577354590.
//
// Some tiler GLES drivers (ARM Mali, Qualcomm Adreno <= 6xx, see crbug.com/550489336) drop a clear
// whose value matches the previous clear of the attachment if the attachment was invalidated in
// between. If that happens to a clear Dawn relies on (a loadOp clear, or the lazy zero-clear of an
// uninitialized subresource), stale memory can become visible to the application.
//
// On a Pixel 4 (Adreno 640) the defect was observed only when the second clear is issued on the
// same GL framebuffer object that was previously drawn to, cleared and invalidated. Dawn's GL
// backend uses a fresh framebuffer object per render pass and per lazy clear, so these sequences
// are expected to pass. These tests guard that, using every pass shape that WebGPU can express
// around a clear + discard, so that a change in how Dawn manages framebuffers (or a driver with a
// differently keyed clear cache) is caught on the GLES bots.
//
// Each test primes the texture with a known non-zero pattern (standing in for stale memory), runs
// a sequence of render passes, then reads the texture back and expects only the final value.

constexpr uint32_t kSize = 256;
constexpr wgpu::TextureFormat kFormat = wgpu::TextureFormat::RGBA8Unorm;
constexpr utils::RGBA8 kPrimeColor(0xAB, 0xCD, 0xEF, 0x77);
constexpr utils::RGBA8 kZero(0, 0, 0, 0);
constexpr utils::RGBA8 kOne(255, 255, 255, 255);

enum class Load { Load, Clear0, Clear1 };

struct Pass {
    Load load;
    bool draw;
    wgpu::StoreOp store;
};

constexpr Pass kClear0Discard = {Load::Clear0, false, wgpu::StoreOp::Discard};
constexpr Pass kClear0Store = {Load::Clear0, false, wgpu::StoreOp::Store};
constexpr Pass kClear1Discard = {Load::Clear1, false, wgpu::StoreOp::Discard};
constexpr Pass kClear1Store = {Load::Clear1, false, wgpu::StoreOp::Store};
constexpr Pass kLoadStore = {Load::Load, false, wgpu::StoreOp::Store};
constexpr Pass kLoadDrawStore = {Load::Load, true, wgpu::StoreOp::Store};
constexpr Pass kLoadDrawDiscard = {Load::Load, true, wgpu::StoreOp::Discard};
constexpr Pass kClear0DrawStore = {Load::Clear0, true, wgpu::StoreOp::Store};
constexpr Pass kClear0DrawDiscard = {Load::Clear0, true, wgpu::StoreOp::Discard};
constexpr Pass kClear1DrawStore = {Load::Clear1, true, wgpu::StoreOp::Store};

class ClearAfterInvalidateTests : public DawnTest {
  protected:
    void SetUp() override {
        DawnTest::SetUp();

        utils::ComboRenderPipelineDescriptor desc;
        desc.vertex.module = utils::CreateShaderModule(device, R"(
            @vertex fn main(@builtin(vertex_index) i : u32) -> @builtin(position) vec4f {
                // Full-screen triangle.
                let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
                return vec4f(p * 2.0 - 1.0, 0.0, 1.0);
            })");
        desc.cFragment.module = utils::CreateShaderModule(device, R"(
            @fragment fn main() -> @location(0) vec4f {
                return vec4f(0.0, 1.0, 0.0, 1.0);
            })");
        desc.cTargets[0].format = kFormat;
        mPipeline = device.CreateRenderPipeline(&desc);
    }

    wgpu::Texture CreatePrimedTexture() {
        wgpu::TextureDescriptor desc;
        desc.size = {kSize, kSize, 1};
        desc.format = kFormat;
        desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc |
                     wgpu::TextureUsage::CopyDst;
        wgpu::Texture texture = device.CreateTexture(&desc);

        std::vector<utils::RGBA8> data(kSize * kSize, kPrimeColor);
        wgpu::TexelCopyTextureInfo dst = utils::CreateTexelCopyTextureInfo(texture);
        wgpu::TexelCopyBufferLayout layout =
            utils::CreateTexelCopyBufferLayout(0, kSize * sizeof(utils::RGBA8));
        wgpu::Extent3D size = {kSize, kSize, 1};
        queue.WriteTexture(&dst, data.data(), data.size() * sizeof(utils::RGBA8), &layout, &size);
        return texture;
    }

    void EncodePass(wgpu::CommandEncoder encoder, wgpu::TextureView view, const Pass& p) {
        utils::ComboRenderPassDescriptor rp({view});
        rp.cColorAttachments[0].loadOp =
            p.load == Load::Load ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear;
        float v = p.load == Load::Clear1 ? 1.0f : 0.0f;
        rp.cColorAttachments[0].clearValue = {v, v, v, v};
        rp.cColorAttachments[0].storeOp = p.store;
        wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&rp);
        if (p.draw) {
            pass.SetPipeline(mPipeline);
            pass.Draw(3);
        }
        pass.End();
    }

    // Runs `passes` on a primed texture and checks that the texture reads back as `expected`
    // everywhere. Each pass is run both in a single command buffer and with a submit per pass.
    void RunSequence(std::vector<Pass> passes, utils::RGBA8 expected) {
        std::vector<utils::RGBA8> expectedData(kSize * kSize, expected);
        for (bool submitEachPass : {false, true}) {
            SCOPED_TRACE(submitEachPass ? "submit per pass" : "single submit");
            wgpu::Texture texture = CreatePrimedTexture();
            wgpu::TextureView view = texture.CreateView();

            wgpu::CommandEncoder encoder = device.CreateCommandEncoder();
            for (const Pass& p : passes) {
                EncodePass(encoder, view, p);
                if (submitEachPass) {
                    wgpu::CommandBuffer commands = encoder.Finish();
                    queue.Submit(1, &commands);
                    encoder = device.CreateCommandEncoder();
                }
            }
            wgpu::CommandBuffer commands = encoder.Finish();
            queue.Submit(1, &commands);

            EXPECT_TEXTURE_EQ(expectedData.data(), texture, {0, 0}, {kSize, kSize});
        }
    }

    wgpu::RenderPipeline mPipeline;
};

// Shapes without draws, reported in crbug.com/576671933 and crbug.com/577354590.

// clear(0)+discard, then the lazy clear on copyTextureToBuffer.
TEST_P(ClearAfterInvalidateTests, Clear0Discard) {
    RunSequence({kClear0Discard}, kZero);
}

// clear(0)+discard, then load+store (frontend rewrites to clear(0)).
TEST_P(ClearAfterInvalidateTests, Clear0Discard_LoadStore) {
    RunSequence({kClear0Discard, kLoadStore}, kZero);
}

// clear(0)+discard, then an application clear(0)+store.
TEST_P(ClearAfterInvalidateTests, Clear0Discard_Clear0Store) {
    RunSequence({kClear0Discard, kClear0Store}, kZero);
}

// Same with a non-zero clear value.
TEST_P(ClearAfterInvalidateTests, Clear1Discard_Clear1Store) {
    RunSequence({kClear1Discard, kClear1Store}, kOne);
}

// Shapes with a prior draw, matching the sequence that reproduces the driver defect on the same
// framebuffer object (draw -> clear -> invalidate -> same-value clear).

TEST_P(ClearAfterInvalidateTests, LoadDrawStore_Clear0Discard) {
    RunSequence({kLoadDrawStore, kClear0Discard}, kZero);
}

TEST_P(ClearAfterInvalidateTests, LoadDrawStore_Clear0Discard_LoadStore) {
    RunSequence({kLoadDrawStore, kClear0Discard, kLoadStore}, kZero);
}

TEST_P(ClearAfterInvalidateTests, LoadDrawStore_Clear0Discard_Clear0Store) {
    RunSequence({kLoadDrawStore, kClear0Discard, kClear0Store}, kZero);
}

TEST_P(ClearAfterInvalidateTests, Clear0DrawStore_Clear0Discard) {
    RunSequence({kClear0DrawStore, kClear0Discard}, kZero);
}

TEST_P(ClearAfterInvalidateTests, Clear0DrawStore_Clear0Discard_LoadStore) {
    RunSequence({kClear0DrawStore, kClear0Discard, kLoadStore}, kZero);
}

TEST_P(ClearAfterInvalidateTests, LoadDrawDiscard_Clear0Discard) {
    RunSequence({kLoadDrawDiscard, kClear0Discard}, kZero);
}

TEST_P(ClearAfterInvalidateTests, LoadDrawDiscard_Clear0Discard_LoadStore) {
    RunSequence({kLoadDrawDiscard, kClear0Discard, kLoadStore}, kZero);
}

TEST_P(ClearAfterInvalidateTests, Clear0DrawDiscard) {
    RunSequence({kClear0DrawDiscard}, kZero);
}

TEST_P(ClearAfterInvalidateTests, Clear0DrawDiscard_LoadStore) {
    RunSequence({kClear0DrawDiscard, kLoadStore}, kZero);
}

TEST_P(ClearAfterInvalidateTests, Clear0DrawDiscard_Clear0DrawDiscard) {
    RunSequence({kClear0DrawDiscard, kClear0DrawDiscard}, kZero);
}

TEST_P(ClearAfterInvalidateTests, Clear1DrawStore_Clear1Discard_Clear1Store) {
    RunSequence({kClear1DrawStore, kClear1Discard, kClear1Store}, kOne);
}

DAWN_INSTANTIATE_TEST(ClearAfterInvalidateTests,
                      D3D11Backend(),
                      D3D12Backend(),
                      MetalBackend(),
                      OpenGLBackend(),
                      OpenGLESBackend(),
                      OpenGLESBackend({"gl_defer"}),
                      VulkanBackend());

}  // anonymous namespace
}  // namespace dawn
