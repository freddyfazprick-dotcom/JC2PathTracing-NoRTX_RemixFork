// Checks src/dxvk/dxvk_software_rt.h. Needs no GPU, no Windows and no meson:
//   g++ -std=c++17 -Wall -Wextra -Werror -Iinclude/vulkan/include -Isrc/dxvk tests/software_rt_test.cpp -o /tmp/t && /tmp/t
#include <cstdio>
#include "dxvk_software_rt.h"

using namespace dxvk::softwareRt;

static int s_failures = 0;
#define CHECK(condition) do { if (!(condition)) { std::printf("FAILED line %d: %s\n", __LINE__, #condition); s_failures++; } } while (0)

int main() {
  constexpr HardwareSupport kAll { true, true, true, true };
  CHECK(!isNeeded(false, kAll));
  CHECK(isNeeded(true, kAll));
  CHECK(isNeeded(false, HardwareSupport {}));
  // One missing extension is enough
  for (int missing = 0; missing < 4; missing++) {
    CHECK(isNeeded(false, HardwareSupport { missing != 0, missing != 1, missing != 2, missing != 3 }));
  }

  // Barriers keep their meaning: ray tracing work becomes compute work and never vanishes
  CHECK(translateStages(VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR) == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  CHECK(translateStages(VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_TRANSFER_BIT)
        == (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT));
  CHECK(translateAccess(VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR) == VK_ACCESS_SHADER_READ_BIT);
  CHECK(translateAccess(VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_INDEX_READ_BIT)
        == (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDEX_READ_BIT));

  // Whatever does not concern ray tracing passes through
  for (uint32_t bit = 0; bit < 31; bit++) {
    const uint32_t flag = 1u << bit;
    CHECK((flag & kHardwareStages) || translateStages(flag) == flag);
    CHECK((flag & kHardwareAccess) || translateAccess(flag) == flag);
    CHECK((flag & kHardwareBufferUsage) || translateBufferUsage(flag) == flag);
    CHECK(!(translateStages(flag) & kHardwareStages) && translateStages(flag) != 0);
    CHECK(!(translateAccess(flag) & kHardwareAccess) && translateAccess(flag) != 0);
    CHECK(!(translateBufferUsage(flag) & kHardwareBufferUsage));
  }
  CHECK(translateStages(0) == 0 && translateAccess(0) == 0 && translateBufferUsage(0) == 0);

  std::printf(s_failures ? "%d checks failed\n" : "software_rt_test: all checks passed\n", s_failures);
  return s_failures ? 1 : 0;
}
