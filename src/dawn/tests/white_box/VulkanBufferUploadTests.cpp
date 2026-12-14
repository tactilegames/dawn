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
#include <cstring>
#include <string>
#include <string_view>

#include "absl/cleanup/cleanup.h"
#include "src/dawn/native/Queue.h"
#include "src/dawn/native/vulkan/BufferVk.h"
#include "src/dawn/native/vulkan/DeviceVk.h"
#include "src/dawn/native/vulkan/ResourceHeapVk.h"
#include "src/dawn/tests/DawnTest.h"
#include "src/dawn/utils/WGPUHelpers.h"

namespace dawn::native::vulkan {

class VulkanBufferUploadTests : public DawnTest {
  protected:
    wgpu::Buffer MakeCopyBuffer(uint64_t size) {
        wgpu::BufferDescriptor desc;
        desc.size = size;
        desc.usage = wgpu::BufferUsage::CopySrc | wgpu::BufferUsage::CopyDst;
        return device.CreateBuffer(&desc);
    }

    void ClearAndWait(const wgpu::Buffer& buffer, uint64_t size) {
        auto encoder = device.CreateCommandEncoder();
        encoder.ClearBuffer(buffer, 0, size);
        auto commands = encoder.Finish();
        queue.Submit(1, &commands);
        WaitForAllOperations();
    }

    static VkMappedMemoryRange CacheRange(const ResourceMemoryAllocation& allocation,
                                          VkDeviceSize offset,
                                          VkDeviceSize size) {
        return Buffer::GetMappedMemoryRange(allocation, offset, size, 64);
    }

    static const ResourceMemoryAllocation& Allocation(const Buffer* buffer) {
        return buffer->mMemoryAllocation;
    }

#if defined(DAWN_ENABLE_ERROR_INJECTION)
    void CheckCacheFailure(uint64_t injectionIndex, const char* operation, bool expectNoWrite) {
        DAWN_TEST_UNSUPPORTED_IF(!HasToggleEnabled("lazy_clear_resource_on_first_use"));

        auto* deviceVk = ToBackend(FromAPI(device.Get()));
        auto* queueBase = FromAPI(queue.Get());
        constexpr std::array<uint32_t, 4> kInitial = {1, 2, 3, 4};
        auto buffer = MakeCopyBuffer(sizeof(kInitial));
        auto* bufferVk = ToBackend(FromAPI(buffer.Get()));
        DAWN_TEST_UNSUPPORTED_IF(!bufferVk->IsHostVisibleForTesting());

        const auto& allocation = Allocation(bufferVk);
        const auto* heap = ToBackend(allocation.GetResourceHeap());
        const auto atomSize = deviceVk->GetDeviceInfo().properties.limits.nonCoherentAtomSize;
        DAWN_TEST_UNSUPPORTED_IF(allocation.GetOffset() % atomSize != 0);

        // Route coherent adapters through the same Vulkan calls so fault injection is portable.
        const bool wasCoherent = bufferVk->mHostCoherent;
        bufferVk->mHostCoherent = false;
        absl::Cleanup restoreCoherency = [&] { bufferVk->mHostCoherent = wasCoherent; };

        queue.WriteBuffer(buffer, 0, kInitial.data(), sizeof(kInitial));
        ASSERT_FALSE(bufferVk->NeedsInitialization());
        bufferVk->SetInitialized(false);
        const size_t lazyClears = deviceVk->GetLazyClearCountForTesting();

        constexpr uint32_t kPartial = 99;
        constexpr std::array<uint32_t, 4> kExpected = {0, kPartial, 0, 0};
        ClearErrorInjector();
        EnableErrorInjector();
        InjectErrorAt(injectionIndex);
        MaybeError upload =
            queueBase->WriteBuffer(bufferVk, sizeof(kPartial), ByteSpanFromRef(kPartial));
        DisableErrorInjector();
        ClearErrorInjector();
        ASSERT_TRUE(upload.IsError());
        auto error = upload.AcquireError();
        EXPECT_EQ(error->GetMessage(),
                  std::string(operation) + " failed with VK_FAKE_ERROR_FOR_TESTING");
        EXPECT_TRUE(bufferVk->NeedsInitialization());
        EXPECT_EQ(deviceVk->GetLazyClearCountForTesting(), lazyClears);

        {
            void* mapped = nullptr;
            VkDeviceMemory memory = heap->GetMemory();
            ASSERT_EQ(deviceVk->fn.MapMemory(deviceVk->GetVkDevice(), memory,
                                             allocation.GetOffset(), VK_WHOLE_SIZE, 0, &mapped),
                      VK_SUCCESS);
            absl::Cleanup unmap = [&] {
                deviceVk->fn.UnmapMemory(deviceVk->GetVkDevice(), memory);
            };
            if (expectNoWrite || wasCoherent) {
                const VkMappedMemoryRange range = Buffer::GetMappedMemoryRange(
                    allocation, 0, sizeof(kInitial), checked_cast<size_t>(atomSize));
                ASSERT_EQ(
                    deviceVk->fn.InvalidateMappedMemoryRanges(deviceVk->GetVkDevice(), 1, &range),
                    VK_SUCCESS);
                const auto& expected = expectNoWrite ? kInitial : kExpected;
                EXPECT_EQ(std::memcmp(mapped, expected.data(), sizeof(expected)), 0);
            }
        }

        // Retry through the internal entry point to verify backend cleanup.
        ASSERT_TRUE(queueBase->WriteBuffer(bufferVk, sizeof(kPartial), ByteSpanFromRef(kPartial))
                        .IsSuccess());
        EXPECT_FALSE(bufferVk->NeedsInitialization());
        EXPECT_EQ(deviceVk->GetLazyClearCountForTesting(), lazyClears + 1);
        EXPECT_BUFFER_U32_RANGE_EQ(kExpected.data(), buffer, 0, kExpected.size());
    }

    void CheckCreateBufferCacheOOM() {
        DAWN_TEST_UNSUPPORTED_IF(!HasToggleEnabled("lazy_clear_resource_on_first_use"));

        auto* deviceVk = ToBackend(FromAPI(device.Get()));
        wgpu::BufferDescriptor desc;
        desc.size = 1;
        desc.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst;
        auto probe = device.CreateBuffer(&desc);
        auto* probeVk = ToBackend(FromAPI(probe.Get()));
        const auto* heap = ToBackend(Allocation(probeVk).GetResourceHeap());

        // Simulate non-coherent memory in Dawn's per-device copy of the memory properties.
        auto& flags = const_cast<VulkanDeviceInfo&>(deviceVk->GetDeviceInfo())
                          .memoryTypes[heap->GetMemoryType()]
                          .propertyFlags;
        const auto originalFlags = flags;
        flags &= ~VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        absl::Cleanup restoreCoherency = [&] { flags = originalFlags; };

        ClearErrorInjector();
        EnableErrorInjector();
        probe = device.CreateBuffer(&desc);
        DisableErrorInjector();
        const uint64_t injectionCount = AcquireErrorInjectorCallCount();
        probeVk = ToBackend(FromAPI(probe.Get()));
        ASSERT_FALSE(probeVk->IsError());
        ASSERT_FALSE(probeVk->mHostCoherent);

        // Padding initialization ends with invalidate and flush, each offering OOM then internal.
        ASSERT_GE(injectionCount, 4u);
        const std::array cacheCalls = {"vkInvalidateMappedMemoryRanges",
                                       "vkFlushMappedMemoryRanges"};
        for (size_t i = 0; i < cacheCalls.size(); ++i) {
            const uint64_t injectionIndex = injectionCount - 4 + 2 * i;
            const std::string expectedMessage =
                std::string(cacheCalls[i]) + " failed with VK_FAKE_DEVICE_OOM_FOR_TESTING";
            device.PushErrorScope(wgpu::ErrorFilter::OutOfMemory);
            EnableErrorInjector();
            InjectErrorAt(injectionIndex);
            auto buffer = device.CreateBuffer(&desc);
            DisableErrorInjector();
            ClearErrorInjector();

            EXPECT_TRUE(FromAPI(buffer.Get())->IsError());
            bool popped = false;
            device.PopErrorScope(
                wgpu::CallbackMode::AllowProcessEvents,
                [&](wgpu::PopErrorScopeStatus status, wgpu::ErrorType type, wgpu::StringView message) {
                    EXPECT_EQ(status, wgpu::PopErrorScopeStatus::Success);
                    EXPECT_EQ(type, wgpu::ErrorType::OutOfMemory);
                    EXPECT_NE(std::string_view(message).find(expectedMessage),
                              std::string_view::npos);
                    popped = true;
                });
            while (!popped) {
                WaitABit();
            }

            auto alive = deviceVk->ValidateIsAlive();
            ASSERT_TRUE(alive.IsSuccess());
        }
    }

    void CheckPersistentMappingAfterCacheFailure() {
        constexpr uint32_t kFirst = 7;
        constexpr uint32_t kRetry = 42;
        wgpu::BufferDescriptor desc;
        desc.size = sizeof(kFirst);
        desc.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst;
        auto buffer = device.CreateBuffer(&desc);
        auto* bufferVk = ToBackend(FromAPI(buffer.Get()));

        const bool wasCoherent = bufferVk->mHostCoherent;
        bufferVk->mHostCoherent = false;
        absl::Cleanup restoreCoherency = [&] { bufferVk->mHostCoherent = wasCoherent; };

        auto* queueBase = FromAPI(queue.Get());
        ClearErrorInjector();
        EnableErrorInjector();
        // A persistent mapping skips vkMapMemory. Inject the generic flush failure.
        InjectErrorAt(3);
        auto upload = queueBase->WriteBuffer(bufferVk, 0, ByteSpanFromRef(kFirst));
        DisableErrorInjector();
        ClearErrorInjector();
        ASSERT_TRUE(upload.IsError());
        EXPECT_EQ(upload.AcquireError()->GetMessage(),
                  "vkFlushMappedMemoryRanges failed with VK_FAKE_ERROR_FOR_TESTING");

        ASSERT_TRUE(queueBase->WriteBuffer(bufferVk, 0, ByteSpanFromRef(kRetry)).IsSuccess());
        MapAsyncAndWait(buffer, wgpu::MapMode::Read, 0, sizeof(kRetry));
        uint32_t result = 0;
        ASSERT_EQ(buffer.ReadMappedRange(0, &result, sizeof(result)), wgpu::Status::Success);
        EXPECT_EQ(result, kRetry);
        buffer.Unmap();
    }
#endif
};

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

TEST_P(VulkanBufferUploadTests, NonCoherentCacheRangeUsesHeapOffsets) {
    ResourceHeap heap(VK_NULL_HANDLE, 0, 500);
    AllocationInfo info{
        .mMethod = AllocationMethod::kSubAllocated,
        .mRequestedSize = 372,
    };
    ResourceMemoryAllocation allocation(info, 128, &heap);

    auto partial = CacheRange(allocation, 76, 8);
    EXPECT_EQ(partial.offset, 192u);
    EXPECT_EQ(partial.size, 64u);

    auto acrossAtoms = CacheRange(allocation, 120, 16);
    EXPECT_EQ(acrossAtoms.offset, 192u);
    EXPECT_EQ(acrossAtoms.size, 128u);

    auto atHeapEnd = CacheRange(allocation, 368, 4);
    EXPECT_EQ(atHeapEnd.offset, 448u);
    EXPECT_EQ(atHeapEnd.size, 52u);
}

#if defined(DAWN_ENABLE_ERROR_INJECTION)
TEST_P(VulkanBufferUploadTests, InvalidateFailureSkipsWriteAndUnmaps) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    CheckCacheFailure(3, "vkInvalidateMappedMemoryRanges", true);
}

TEST_P(VulkanBufferUploadTests, FlushFailureLeavesBufferUninitializedAndUnmaps) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    CheckCacheFailure(5, "vkFlushMappedMemoryRanges", false);
}

TEST_P(VulkanBufferUploadTests, CreateBufferCacheOOMPreservesDevice) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    CheckCreateBufferCacheOOM();
}

TEST_P(VulkanBufferUploadTests, CacheFailurePreservesPersistentMapping) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    CheckPersistentMappingAfterCacheFailure();
}
#endif

TEST_P(VulkanBufferUploadTests, RecoversAfterLaterCopyDstWriteInSameSubmission) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    constexpr std::array<uint32_t, 5> kInitial = {1, 2, 3, 4, 5};
    auto buffer = MakeCopyBuffer(sizeof(kInitial));
    auto* bufferVk = ToBackend(FromAPI(buffer.Get()));
    DAWN_TEST_UNSUPPORTED_IF(!bufferVk->IsHostVisibleForTesting());
    queue.WriteBuffer(buffer, 0, kInitial.data(), sizeof(kInitial));
    ClearAndWait(buffer, sizeof(uint32_t));

    const auto priorSerial = bufferVk->GetLastUsageSerial();
    constexpr uint32_t kStaged = 6;
    queue.WriteBuffer(buffer, 0, &kStaged, sizeof(kStaged));
    const auto pendingSerial = bufferVk->GetLastUsageSerial();
    auto* queueBase = FromAPI(queue.Get());
    ASSERT_GT(pendingSerial, priorSerial);
    ASSERT_EQ(pendingSerial, queueBase->GetPendingCommandSerial());

    auto encoder = device.CreateCommandEncoder();
    encoder.ClearBuffer(buffer, sizeof(uint32_t), sizeof(uint32_t));
    auto commands = encoder.Finish();
    queue.Submit(1, &commands);
    WaitForAllOperations();
    ASSERT_EQ(bufferVk->GetLastUsageSerial(), pendingSerial);
    ASSERT_GE(queueBase->GetCompletedCommandSerial(), pendingSerial);

    constexpr uint32_t kDirect = 7;
    queue.WriteBuffer(buffer, 2 * sizeof(uint32_t), &kDirect, sizeof(kDirect));
    EXPECT_EQ(bufferVk->GetLastUsageSerial(), pendingSerial);
    constexpr std::array<uint32_t, 5> kExpected = {kStaged, 0, kDirect, 4, 5};
    EXPECT_BUFFER_U32_RANGE_EQ(kExpected.data(), buffer, 0, kExpected.size());
}

TEST_P(VulkanBufferUploadTests, DestroyAfterStagedWriteBeforeSubmit) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    constexpr uint32_t kValue = 15;
    auto buffer = MakeCopyBuffer(sizeof(kValue));
    auto* bufferVk = ToBackend(FromAPI(buffer.Get()));
    DAWN_TEST_UNSUPPORTED_IF(!bufferVk->IsHostVisibleForTesting());
    ClearAndWait(buffer, sizeof(kValue));

    const auto priorSerial = bufferVk->GetLastUsageSerial();
    queue.WriteBuffer(buffer, 0, &kValue, sizeof(kValue));
    const auto pendingSerial = bufferVk->GetLastUsageSerial();
    auto* queueBase = FromAPI(queue.Get());
    ASSERT_GT(pendingSerial, priorSerial);
    ASSERT_EQ(pendingSerial, queueBase->GetPendingCommandSerial());
    buffer.Destroy();
    ASSERT_EQ(bufferVk->GetHandle(), VK_NULL_HANDLE);
    queue.Submit(0, nullptr);
    WaitForAllOperations();
    EXPECT_GE(queueBase->GetCompletedCommandSerial(), pendingSerial);
}

TEST_P(VulkanBufferUploadTests, OneSuballocationRecoversWhileSiblingIsBusy) {
    DAWN_TEST_UNSUPPORTED_IF(UsesWire());
    DAWN_TEST_UNSUPPORTED_IF(HasToggleEnabled("disable_resource_suballocation"));

    constexpr std::array<uint32_t, 4> kStaged = {1, 2, 3, 4};
    auto first = MakeCopyBuffer(sizeof(kStaged));
    auto second = MakeCopyBuffer(sizeof(kStaged));
    auto* firstVk = ToBackend(FromAPI(first.Get()));
    auto* secondVk = ToBackend(FromAPI(second.Get()));
    DAWN_TEST_UNSUPPORTED_IF(!firstVk->IsHostVisibleForTesting() ||
                             !secondVk->IsHostVisibleForTesting());
    ASSERT_EQ(Allocation(firstVk).GetInfo().mMethod, AllocationMethod::kSubAllocated);
    ASSERT_EQ(Allocation(secondVk).GetInfo().mMethod, AllocationMethod::kSubAllocated);
    ASSERT_EQ(Allocation(firstVk).GetResourceHeap(), Allocation(secondVk).GetResourceHeap());
    ASSERT_NE(Allocation(firstVk).GetOffset(), Allocation(secondVk).GetOffset());

    ClearAndWait(first, sizeof(kStaged));
    ClearAndWait(second, sizeof(kStaged));
    auto* queueBase = FromAPI(queue.Get());

    auto priorSerial = firstVk->GetLastUsageSerial();
    queue.WriteBuffer(first, 0, kStaged.data(), sizeof(kStaged));
    const auto recoveredSerial = firstVk->GetLastUsageSerial();
    ASSERT_GT(recoveredSerial, priorSerial);
    queue.Submit(0, nullptr);
    WaitForAllOperations();

    priorSerial = secondVk->GetLastUsageSerial();
    queue.WriteBuffer(second, 0, kStaged.data(), sizeof(kStaged));
    const auto busySerial = secondVk->GetLastUsageSerial();
    ASSERT_GT(busySerial, priorSerial);
    queueBase->ForceEventualFlushOfCommands();
    MaybeError submit = queueBase->SubmitPendingCommands();
    if (submit.IsError()) {
        FAIL() << submit.AcquireError()->GetMessage();
    }
    ASSERT_EQ(queueBase->GetLastSubmittedCommandSerial(), busySerial);
    ASSERT_LT(queueBase->GetCompletedCommandSerial(), busySerial);

    constexpr uint32_t kDirect = 7;
    queue.WriteBuffer(first, sizeof(uint32_t), &kDirect, sizeof(kDirect));
    EXPECT_EQ(firstVk->GetLastUsageSerial(), recoveredSerial);
    EXPECT_LT(queueBase->GetCompletedCommandSerial(), busySerial);

    constexpr uint32_t kFallback = 8;
    queue.WriteBuffer(second, sizeof(uint32_t), &kFallback, sizeof(kFallback));
    EXPECT_GT(secondVk->GetLastUsageSerial(), busySerial);
    constexpr std::array<uint32_t, 4> kExpectedFirst = {1, kDirect, 3, 4};
    constexpr std::array<uint32_t, 4> kExpectedSecond = {1, kFallback, 3, 4};
    EXPECT_BUFFER_U32_RANGE_EQ(kExpectedFirst.data(), first, 0, kExpectedFirst.size());
    EXPECT_BUFFER_U32_RANGE_EQ(kExpectedSecond.data(), second, 0, kExpectedSecond.size());
}

DAWN_INSTANTIATE_TEST(VulkanBufferUploadTests,
                      VulkanBackend(),
                      VulkanBackend({"disable_resource_suballocation"}));

}  // namespace dawn::native::vulkan
