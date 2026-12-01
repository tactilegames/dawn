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

#include <array>
#include <cstdint>

#include "src/dawn/native/Queue.h"
#include "src/dawn/native/vulkan/BufferVk.h"
#include "src/dawn/native/vulkan/DeviceVk.h"
#include "src/dawn/tests/DawnTest.h"
#include "src/dawn/utils/WGPUHelpers.h"

namespace dawn::native::vulkan {
namespace {

class VulkanBufferUploadTests : public DawnTest {};

TEST_P(VulkanBufferUploadTests, RecoversAfterBusyUpload) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());

    constexpr std::array<uint32_t, 5> kInitial = {1, 2, 3, 4, 5};
    wgpu::BufferDescriptor desc;
    desc.size = sizeof(kInitial);
    desc.usage = wgpu::BufferUsage::CopySrc | wgpu::BufferUsage::CopyDst;
    wgpu::Buffer buffer = device.CreateBuffer(&desc);
    auto* bufferVk = ToBackend(FromAPI(buffer.Get()));
    DAWN_TEST_UNSUPPORTED_IF(!bufferVk->IsHostVisibleForTesting());

    auto idleSerial = bufferVk->GetLastUsageSerial();
    queue.WriteBuffer(buffer, 0, kInitial.data(), sizeof(kInitial));
    ASSERT_EQ(bufferVk->GetLastUsageSerial(), idleSerial);

    constexpr std::array<uint32_t, 2> kPending = {6, 99};
    wgpu::BufferDescriptor sourceDesc;
    sourceDesc.size = sizeof(kPending);
    sourceDesc.usage = wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc;
    sourceDesc.mappedAtCreation = true;
    auto source = device.CreateBuffer(&sourceDesc);
    ASSERT_EQ(wgpu::Status::Success, static_cast<wgpu::Status>(source.WriteMappedRange(
                                         0, kPending.data(), sizeof(kPending))));
    source.Unmap();
    // Record a real copy without submitting it, so the destination is busy on every driver.
    {
        auto use = bufferVk->UseInternal();
        MaybeError copy =
            ToBackend(FromAPI(device.Get()))
                ->CopyFromStagingToBuffer(FromAPI(source.Get()), 0, bufferVk, 0, sizeof(kPending));
        if (copy.IsError()) {
            FAIL() << copy.AcquireError()->GetMessage();
        }
    }

    auto pendingSerial = bufferVk->GetLastUsageSerial();
    ASSERT_GT(pendingSerial, idleSerial);
    constexpr uint32_t kFallback = 7;
    queue.WriteBuffer(buffer, sizeof(uint32_t), &kFallback, sizeof(kFallback));
    EXPECT_EQ(bufferVk->GetLastUsageSerial(), pendingSerial);
    queue.Submit(0, nullptr);
    WaitForAllOperations();
    ASSERT_GE(FromAPI(queue.Get())->GetCompletedCommandSerial(), pendingSerial);

    constexpr uint32_t kPartial = 8;
    queue.WriteBuffer(buffer, 2 * sizeof(uint32_t), &kPartial, sizeof(kPartial));
    EXPECT_EQ(bufferVk->GetLastUsageSerial(), pendingSerial);
    constexpr std::array<uint32_t, 5> kAfterPartial = {kPending[0], kFallback, kPartial, 4, 5};
    EXPECT_BUFFER_U32_RANGE_EQ(kAfterPartial.data(), buffer, 0, kAfterPartial.size());
    WaitForAllOperations();

    idleSerial = bufferVk->GetLastUsageSerial();
    constexpr std::array<uint32_t, 5> kFull = {9, 10, 11, 12, 13};
    queue.WriteBuffer(buffer, 0, kFull.data(), sizeof(kFull));
    EXPECT_EQ(bufferVk->GetLastUsageSerial(), idleSerial);
    EXPECT_BUFFER_U32_RANGE_EQ(kFull.data(), buffer, 0, kFull.size());
}

TEST_P(VulkanBufferUploadTests, LaterStorageWriteRequiresNewHostBarrier) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());

    constexpr std::array<uint32_t, 5> kInitial = {1, 2, 3, 4, 5};
    wgpu::BufferDescriptor desc;
    desc.size = sizeof(kInitial);
    desc.usage =
        wgpu::BufferUsage::CopySrc | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Storage;
    wgpu::Buffer buffer = device.CreateBuffer(&desc);
    auto* bufferVk = ToBackend(FromAPI(buffer.Get()));
    DAWN_TEST_UNSUPPORTED_IF(!bufferVk->IsHostVisibleForTesting());
    auto* queueBase = FromAPI(queue.Get());
    auto initialSerial = bufferVk->GetLastUsageSerial();
    queue.WriteBuffer(buffer, 0, kInitial.data(), sizeof(kInitial));
    ASSERT_EQ(bufferVk->GetLastUsageSerial(), initialSerial);

    wgpu::ComputePipelineDescriptor pipelineDesc;
    pipelineDesc.compute.module = utils::CreateShaderModule(device, R"(
        @group(0) @binding(0) var<storage, read_write> data : array<u32>;
        @compute @workgroup_size(1) fn main() {
            data[4] = data[4] + 1;
        }
    )");
    wgpu::ComputePipeline pipeline = device.CreateComputePipeline(&pipelineDesc);
    wgpu::BindGroup group =
        utils::MakeBindGroup(device, pipeline.GetBindGroupLayout(0), {{0, buffer}});
    auto dispatchAndWait = [&] {
        auto encoder = device.CreateCommandEncoder();
        auto pass = encoder.BeginComputePass();
        pass.SetPipeline(pipeline);
        pass.SetBindGroup(0, group);
        pass.DispatchWorkgroups(1);
        pass.End();
        auto commands = encoder.Finish();
        queue.Submit(1, &commands);
        WaitForAllOperations();
    };

    for (uint32_t value : {6u, 7u}) {
        dispatchAndWait();
        auto shaderSerial = bufferVk->GetLastUsageSerial();
        ASSERT_GE(queueBase->GetCompletedCommandSerial(), shaderSerial);
        queue.WriteBuffer(buffer, 0, &value, sizeof(value));
        ASSERT_GT(bufferVk->GetLastUsageSerial(), shaderSerial);
        queue.Submit(0, nullptr);
        WaitForAllOperations();

        auto stagingSerial = bufferVk->GetLastUsageSerial();
        ASSERT_GE(queueBase->GetCompletedCommandSerial(), stagingSerial);
        queue.WriteBuffer(buffer, sizeof(uint32_t), &value, sizeof(value));
        EXPECT_EQ(bufferVk->GetLastUsageSerial(), stagingSerial);
    }

    constexpr std::array<uint32_t, 5> kExpected = {7, 7, 3, 4, 7};
    EXPECT_BUFFER_U32_RANGE_EQ(kExpected.data(), buffer, 0, kExpected.size());
}

DAWN_INSTANTIATE_TEST(VulkanBufferUploadTests,
                      VulkanBackend(),
                      VulkanBackend({"disable_resource_suballocation"}));

}  // anonymous namespace
}  // namespace dawn::native::vulkan
