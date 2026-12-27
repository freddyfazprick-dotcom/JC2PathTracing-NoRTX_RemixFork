#pragma once

#include <vulkan/vulkan.h>

// Running Remix on GPUs without ray tracing hardware.
// Everything here is a pure function, so that tests/software_rt_test.cpp can check it without a GPU or Windows.
namespace dxvk::softwareRt {

  // Which of the hardware ray tracing extensions a GPU offers.
  struct HardwareSupport {
    bool accelerationStructure = false;
    bool rayQuery = false;
    bool rayTracingPipeline = false;
    bool deferredHostOperations = false;
  };

  // Remix's own passes need all four, so a GPU that lacks one of them takes the software path as well.
  constexpr bool isNeeded(const bool isForced, const HardwareSupport& support) {
    return isForced
        || !support.accelerationStructure
        || !support.rayQuery
        || !support.rayTracingPipeline
        || !support.deferredHostOperations;
  }

  constexpr VkPipelineStageFlags kHardwareStages =
    VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;

  constexpr VkAccessFlags kHardwareAccess =
    VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;

  constexpr VkBufferUsageFlags kHardwareBufferUsage =
    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
    VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR;

  // Software rays run in compute shaders, so a barrier for ray tracing work becomes one for compute work.
  constexpr VkPipelineStageFlags translateStages(const VkPipelineStageFlags stages) {
    return (stages & kHardwareStages)
      ? (stages & ~kHardwareStages) | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
      : stages;
  }

  constexpr VkAccessFlags translateAccess(const VkAccessFlags access) {
    VkAccessFlags result = access & ~kHardwareAccess;
    if (access & VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR) {
      result |= VK_ACCESS_SHADER_READ_BIT;
    }
    if (access & VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR) {
      result |= VK_ACCESS_SHADER_WRITE_BIT;
    }
    return result;
  }

  constexpr VkBufferUsageFlags translateBufferUsage(const VkBufferUsageFlags usage) {
    return usage & ~kHardwareBufferUsage;
  }

}
