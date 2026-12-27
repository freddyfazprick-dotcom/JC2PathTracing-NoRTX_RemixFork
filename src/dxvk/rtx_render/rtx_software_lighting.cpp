#include "rtx_software_lighting.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "dxvk_device.h"
#include "dxvk_scoped_annotation.h"
#include "rtx_context.h"
#include "rtx_shader_manager.h"
#include "rtx/pass/software_lighting/software_lighting.h"

#include <rtx_shaders/software_trace.h>
#include <rtx_shaders/software_filter.h>
#include <rtx_shaders/software_resolve.h>

namespace dxvk {
  namespace {
    // The shader and the C++ side read the same bytes, so the layout must not contain hidden padding.
    static_assert(offsetof(SoftwareLightingArgs, width) == 192);
    static_assert(offsetof(SoftwareLightingArgs, lights) == 240);
    static_assert(sizeof(SoftwareLightingArgs) == 240 + SOFTWARE_LIGHTING_MAX_LIGHTS * 32);

    class SoftwareTraceShader : public ManagedShader {
      SHADER_SOURCE(SoftwareTraceShader, VK_SHADER_STAGE_COMPUTE_BIT, software_trace)

      BEGIN_PARAMETER()
        CONSTANT_BUFFER(SOFTWARE_LIGHTING_BINDING_CONSTANTS)
        STRUCTURED_BUFFER(SOFTWARE_TRACE_BINDING_NODES)
        STRUCTURED_BUFFER(SOFTWARE_TRACE_BINDING_TRIANGLES)
        STRUCTURED_BUFFER(SOFTWARE_TRACE_BINDING_INSTANCES)
        TEXTURE2D(SOFTWARE_TRACE_BINDING_PREVIOUS_LIGHTING_INPUT)
        TEXTURE2D(SOFTWARE_TRACE_BINDING_PREVIOUS_SURFACE_INPUT)
        RW_TEXTURE2D(SOFTWARE_TRACE_BINDING_LIGHTING_OUTPUT)
        RW_TEXTURE2D(SOFTWARE_TRACE_BINDING_SURFACE_OUTPUT)
        RW_TEXTURE2D(SOFTWARE_TRACE_BINDING_ALBEDO_OUTPUT)
      END_PARAMETER()
    };

    class SoftwareFilterShader : public ManagedShader {
      SHADER_SOURCE(SoftwareFilterShader, VK_SHADER_STAGE_COMPUTE_BIT, software_filter)

      PUSH_CONSTANTS(SoftwareFilterArgs)

      BEGIN_PARAMETER()
        CONSTANT_BUFFER(SOFTWARE_LIGHTING_BINDING_CONSTANTS)
        TEXTURE2D(SOFTWARE_FILTER_BINDING_LIGHTING_INPUT)
        TEXTURE2D(SOFTWARE_FILTER_BINDING_SURFACE_INPUT)
        RW_TEXTURE2D(SOFTWARE_FILTER_BINDING_LIGHTING_OUTPUT)
      END_PARAMETER()
    };

    class SoftwareResolveShader : public ManagedShader {
      SHADER_SOURCE(SoftwareResolveShader, VK_SHADER_STAGE_COMPUTE_BIT, software_resolve)

      BEGIN_PARAMETER()
        CONSTANT_BUFFER(SOFTWARE_LIGHTING_BINDING_CONSTANTS)
        TEXTURE2D(SOFTWARE_RESOLVE_BINDING_LIGHTING_INPUT)
        TEXTURE2D(SOFTWARE_RESOLVE_BINDING_SURFACE_INPUT)
        TEXTURE2D(SOFTWARE_RESOLVE_BINDING_ALBEDO_INPUT)
        RW_STRUCTURED_BUFFER(SOFTWARE_RESOLVE_BINDING_PACKED_OUTPUT)
        RW_TEXTURE2D(SOFTWARE_RESOLVE_BINDING_IMAGE_OUTPUT)
      END_PARAMETER()
    };

    Rc<DxvkBuffer> createGpuBuffer(DxvkDevice* device, const VkDeviceSize size, const VkBufferUsageFlags usage, const char* name) {
      DxvkBufferCreateInfo info;
      info.size = align(size, CACHE_LINE_SIZE);
      info.usage = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
      info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      return device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, name);
    }

    Vector4 getRow(const Matrix4& matrix, const uint32_t row) {
      return Vector4(matrix[0][row], matrix[1][row], matrix[2][row], matrix[3][row]);
    }

    template<typename T>
    void copyTo(float (&destination)[3], const T& source) {
      destination[0] = source.x;
      destination[1] = source.y;
      destination[2] = source.z;
    }
  }

  SoftwareLighting::SoftwareLighting(DxvkDevice* device)
    : CommonDeviceObject(device) { }

  void SoftwareLighting::onDestroy() {
    m_nodeBuffer = nullptr;
    m_triangleBuffer = nullptr;
    m_instanceBuffer = nullptr;
    m_constantBuffer = nullptr;
    m_packedBuffer = nullptr;
    for (uint32_t i = 0; i < 2; i++) {
      m_lighting[i].reset();
      m_surface[i].reset();
      m_filtered[i].reset();
    }
    m_albedo.reset();
    m_image.reset();

    std::lock_guard lock { m_readbackMutex };
    m_readbacks = {};
  }

  void SoftwareLighting::setMaterial(const uint64_t id, const Material& material) {
    std::lock_guard lock { m_materialMutex };
    m_materials[id] = material;
  }

  SoftwareLighting::Material SoftwareLighting::getMaterial(const uint64_t id) const {
    std::lock_guard lock { m_materialMutex };
    const auto found = m_materials.find(id);
    return found != m_materials.end() ? found->second : Material();
  }

  void SoftwareLighting::setMesh(const uint64_t id, softwareRt::Mesh&& mesh) {
    if (!m_scene) {
      // Leaves hold up to four triangles, and trees of real meshes stay well below one node for two triangles.
      m_scene.emplace(std::max(maxTriangles(), 1024u), std::max(maxTriangles(), 1024u) * 3 / 4);
    }
    if (!m_scene->setMesh(id, std::move(mesh))) {
      ONCE(Logger::warn(str::format("[RTX info] Software ray tracing: the scene is full at ", m_scene->getTriangleCount(),
                                    " triangles, so some meshes are missing. rtx.softwareLighting.maxTriangles raises the limit.")));
    }
  }

  void SoftwareLighting::removeMesh(const uint64_t id) {
    if (m_scene) {
      m_scene->removeMesh(id);
    }
  }

  void SoftwareLighting::setInstance(const uint64_t id, const uint64_t mesh, const softwareRt::Transform& transform) {
    if (m_scene) {
      m_scene->setInstance(id, mesh, transform, 0);
    }
  }

  void SoftwareLighting::removeInstance(const uint64_t id) {
    if (m_scene) {
      m_scene->removeInstance(id);
    }
  }

  void SoftwareLighting::addFrameInstance(const uint64_t mesh, const softwareRt::Transform& transform) {
    if (m_scene) {
      m_scene->addFrameInstance(mesh, transform, 0);
    }
  }

  void SoftwareLighting::setLight(const uint64_t id, const Light& light, const bool isRetained) {
    (isRetained ? m_retainedLights : m_lights)[id] = light;
  }

  void SoftwareLighting::removeLight(const uint64_t id, const bool isRetained) {
    (isRetained ? m_retainedLights : m_lights).erase(id);
  }

  void SoftwareLighting::addFrameLight(const uint64_t id) {
    m_frameLights.push_back(id);
  }

  void SoftwareLighting::setCamera(const Matrix4& worldToView, const Matrix4& viewToProjection) {
    const Matrix4& projection = viewToProjection;
    if (projection[0][0] == 0.0f || projection[1][1] == 0.0f || projection[2][3] == 0.0f) {
      ONCE(Logger::warn("[RTX info] Software ray tracing: ignored a camera without a perspective projection."));
      return;
    }

    // View depth grows along +z in a left-handed view space and along -z in a right-handed one.
    const float side = projection[2][3] > 0.0f ? 1.0f : -1.0f;
    const Vector3 axisX = getRow(worldToView, 0).xyz();
    const Vector3 axisY = getRow(worldToView, 1).xyz();
    const Vector3 axisZ = getRow(worldToView, 2).xyz();
    const Vector3 translation = worldToView[3].xyz();

    Camera camera;
    camera.position = -(axisX * translation.x + axisY * translation.y + axisZ * translation.z);
    camera.right = axisX * (1.0f / projection[0][0]);
    camera.up = axisY * (1.0f / projection[1][1]);
    // The center of the image is off the view axis when the projection is not symmetric.
    camera.forward = axisZ * side - camera.right * (side * projection[2][0]) - camera.up * (side * projection[2][1]);

    const Matrix4 worldToProjection = viewToProjection * worldToView;
    camera.clipX = getRow(worldToProjection, 0);
    camera.clipY = getRow(worldToProjection, 1);
    camera.clipW = getRow(worldToProjection, 3);
    m_camera = camera;
  }

  void SoftwareLighting::createBuffers() {
    m_nodeBuffer = createGpuBuffer(m_device, m_scene->getNodes().size() * sizeof(softwareRt::Node),
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "software scene nodes");
    m_triangleBuffer = createGpuBuffer(m_device, m_scene->getTriangles().size() * sizeof(softwareRt::Triangle),
                                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "software scene triangles");
    m_instanceBuffer = createGpuBuffer(m_device, softwareRt::kMaxInstances * sizeof(softwareRt::Instance),
                                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "software scene instances");
    m_constantBuffer = createGpuBuffer(m_device, sizeof(SoftwareLightingArgs),
                                       VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, "software lighting constants");
  }

  void SoftwareLighting::createImages(Rc<DxvkContext> ctx, const VkExtent3D& extent) {
    for (uint32_t i = 0; i < 2; i++) {
      m_lighting[i] = Resources::createImageResource(ctx, "software lighting", extent, VK_FORMAT_R16G16B16A16_SFLOAT);
      m_surface[i] = Resources::createImageResource(ctx, "software lighting surface", extent, VK_FORMAT_R32G32B32A32_UINT);
      m_filtered[i] = Resources::createImageResource(ctx, "software lighting filtered", extent, VK_FORMAT_R16G16B16A16_SFLOAT);
    }
    m_albedo = Resources::createImageResource(ctx, "software lighting albedo", extent, VK_FORMAT_R8G8B8A8_UNORM);
    m_image = Resources::createImageResource(ctx, "software lighting image", extent, VK_FORMAT_R8G8B8A8_UNORM);

    const VkDeviceSize packedSize = VkDeviceSize(extent.width) * extent.height * 2 * sizeof(uint32_t);
    m_packedBuffer = createGpuBuffer(m_device, packedSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "software lighting packed");

    DxvkBufferCreateInfo info;
    info.size = align(packedSize, CACHE_LINE_SIZE);
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
    info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
    std::lock_guard lock { m_readbackMutex };
    for (Readback& readback : m_readbacks) {
      readback.buffer = m_device->createBuffer(info,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
        DxvkMemoryStats::Category::RTXBuffer, "software lighting readback");
      readback.info = {};
    }

    m_extent = extent;
    Logger::info(str::format("[RTX info] Software ray tracing: tracing light at ", extent.width, "x", extent.height, "."));
  }

  void SoftwareLighting::uploadScene(const Rc<DxvkContext>& ctx) {
    ScopedCpuProfileZone();
    const softwareRt::Scene::Changes changes = m_scene->update();
    const auto upload = [&ctx](const Rc<DxvkBuffer>& buffer, const auto& elements, const uint32_t first, const uint32_t count) {
      if (count > 0) {
        constexpr VkDeviceSize kStride = sizeof(elements[0]);
        ctx->writeToBuffer(buffer, first * kStride, count * kStride, &elements[first]);
      }
    };
    for (const softwareRt::Scene::Upload& range : changes.triangles) {
      upload(m_triangleBuffer, m_scene->getTriangles(), range.first, range.count);
    }
    for (const softwareRt::Scene::Upload& range : changes.nodes) {
      upload(m_nodeBuffer, m_scene->getNodes(), range.first, range.count);
    }
    if (changes.isTopChanged) {
      upload(m_nodeBuffer, m_scene->getNodes(), 0, changes.topNodeCount);
      upload(m_instanceBuffer, m_scene->getInstances(), 0, changes.instanceCount);
    }
  }

  void SoftwareLighting::uploadConstants(const Rc<DxvkContext>& ctx, const bool isHistoryValid) {
    SoftwareLightingArgs args = {};
    args.cameraPosition = vec4(vec3(m_camera->position), 1.0f);
    args.cameraForward = vec4(vec3(m_camera->forward), 0.0f);
    args.cameraRight = vec4(vec3(m_camera->right), 0.0f);
    args.cameraUp = vec4(vec3(m_camera->up), 0.0f);

    const Camera& previous = m_previousCamera ? *m_previousCamera : *m_camera;
    args.previousClipX = previous.clipX;
    args.previousClipY = previous.clipY;
    args.previousClipW = previous.clipW;

    const float metersToUnits = std::max(RtxOptions::getMeterToWorldUnitScale(), 1e-6f);
    args.worldUp = RtxOptions::zUp() ? vec4(0.0f, 0.0f, 1.0f, 0.0f) : vec4(0.0f, 1.0f, 0.0f, 0.0f);
    args.sunDirection = args.worldUp;
    args.skyZenith = vec4(vec3(skyZenith()), groundShare());
    args.skyHorizon = vec4(vec3(skyHorizon()), 0.0f);

    // The strongest distant light becomes the sun. Of the others, the shader gets those that matter most at the camera.
    struct Candidate {
      const Light* light;
      float weight;
    };
    std::vector<Candidate> candidates;
    float sunWeight = 0.0f;
    const auto addLight = [&](const Light& light) {
      const float strength = std::max({ light.radiance.x, light.radiance.y, light.radiance.z });
      if (!(strength > 0.0f)) {
        return;
      }
      if (light.isDistant) {
        const float sine = std::sin(light.radius);
        const Vector3 reflected = light.radiance * (sine * sine);
        if (strength * sine * sine > sunWeight) {
          sunWeight = strength * sine * sine;
          args.sunDirection = vec4(vec3(-normalize(light.positionOrDirection)), std::tan(light.radius));
          args.sunRadiance = vec4(vec3(reflected), 0.0f);
        }
        return;
      }
      const float distanceSquared = lengthSqr(light.positionOrDirection - m_camera->position) + metersToUnits * metersToUnits;
      candidates.push_back({ &light, strength * light.radius * light.radius / distanceSquared });
    };
    for (const auto& [id, light] : m_retainedLights) {
      addLight(light);
    }
    for (const uint64_t id : m_frameLights) {
      const auto found = m_lights.find(id);
      if (found != m_lights.end()) {
        addLight(found->second);
      }
    }
    const size_t lightCount = std::min<size_t>(candidates.size(), SOFTWARE_LIGHTING_MAX_LIGHTS);
    std::partial_sort(candidates.begin(), candidates.begin() + lightCount, candidates.end(), [](const Candidate& a, const Candidate& b) {
      return a.weight > b.weight;
    });
    for (size_t i = 0; i < lightCount; i++) {
      args.lights[i].positionRadius = vec4(vec3(candidates[i].light->positionOrDirection), candidates[i].light->radius);
      args.lights[i].radiance = vec4(vec3(candidates[i].light->radiance), 0.0f);
    }

    args.width = m_extent.width;
    args.height = m_extent.height;
    args.frameIndex = m_frame;
    args.rootNode = m_scene->getRoot();
    args.bounceCount = std::clamp(bounceCount(), 1u, 8u);
    args.lightCount = static_cast<uint32_t>(lightCount);
    args.maxHistoryLength = std::clamp(maxHistoryLength(), 1u, 1000u);
    args.isHistoryValid = isHistoryValid ? 1 : 0;
    args.rayLength = std::max(rayLength(), 1.0f) * metersToUnits;
    args.metersToUnits = metersToUnits;
    args.maxSampleRadiance = std::max(maxSampleRadiance(), 0.01f);
    ctx->writeToBuffer(m_constantBuffer, 0, sizeof(args), &args);
  }

  void SoftwareLighting::dispatch(RtxContext* rtxContext, const Rc<DxvkImage>& targetImage) {
    if (!m_camera || !m_scene || targetImage == nullptr) {
      endFrame();
      return;
    }

    const Rc<RtxContext> ctx = rtxContext;
    ScopedGpuProfileZone(ctx, "Software Lighting");

    const VkExtent3D targetExtent = targetImage->info().extent;
    VkExtent3D extent = { 0, std::clamp(height(), 16u, std::max(targetExtent.height, 16u)), 1 };
    extent.width = std::max(static_cast<uint32_t>(std::lround(double(extent.height) * targetExtent.width / targetExtent.height)), 16u);
    const bool isResized = m_extent.width != extent.width || m_extent.height != extent.height;
    if (m_nodeBuffer == nullptr) {
      createBuffers();
    }
    if (isResized) {
      createImages(ctx, extent);
    }

    m_frame++;
    uploadScene(ctx);
    uploadConstants(ctx, !isResized && m_previousCamera.has_value());

    ctx->setPushConstantBank(DxvkPushConstantBank::RTX);
    const VkExtent3D workgroups = util::computeBlockCount(
      extent, VkExtent3D { SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, 1 });
    const uint32_t current = m_frame & 1;
    const uint32_t previous = current ^ 1;

    {
      ScopedGpuProfileZone(ctx, "Software Trace");
      ctx->bindResourceBuffer(SOFTWARE_LIGHTING_BINDING_CONSTANTS, DxvkBufferSlice(m_constantBuffer));
      ctx->bindResourceBuffer(SOFTWARE_TRACE_BINDING_NODES, DxvkBufferSlice(m_nodeBuffer));
      ctx->bindResourceBuffer(SOFTWARE_TRACE_BINDING_TRIANGLES, DxvkBufferSlice(m_triangleBuffer));
      ctx->bindResourceBuffer(SOFTWARE_TRACE_BINDING_INSTANCES, DxvkBufferSlice(m_instanceBuffer));
      ctx->bindResourceView(SOFTWARE_TRACE_BINDING_PREVIOUS_LIGHTING_INPUT, m_lighting[previous].view, nullptr);
      ctx->bindResourceView(SOFTWARE_TRACE_BINDING_PREVIOUS_SURFACE_INPUT, m_surface[previous].view, nullptr);
      ctx->bindResourceView(SOFTWARE_TRACE_BINDING_LIGHTING_OUTPUT, m_lighting[current].view, nullptr);
      ctx->bindResourceView(SOFTWARE_TRACE_BINDING_SURFACE_OUTPUT, m_surface[current].view, nullptr);
      ctx->bindResourceView(SOFTWARE_TRACE_BINDING_ALBEDO_OUTPUT, m_albedo.view, nullptr);
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, SoftwareTraceShader::getShader());
      ctx->dispatch(workgroups.width, workgroups.height, 1);
    }

    // The history keeps the unfiltered light, so that the blur of the filter does not add up over the frames.
    Rc<DxvkImageView> lighting = m_lighting[current].view;
    {
      ScopedGpuProfileZone(ctx, "Software Filter");
      const uint32_t passCount = std::min(filterPassCount(), 5u);
      for (uint32_t pass = 0; pass < passCount; pass++) {
        SoftwareFilterArgs filterArgs = {};
        filterArgs.stepSize = 1u << pass;
        // Shadows of the sun are sharp, so only the narrow passes smooth them.
        filterArgs.filterSunlight = pass < 2 ? 1 : 0;
        ctx->bindResourceBuffer(SOFTWARE_LIGHTING_BINDING_CONSTANTS, DxvkBufferSlice(m_constantBuffer));
        ctx->bindResourceView(SOFTWARE_FILTER_BINDING_LIGHTING_INPUT, lighting, nullptr);
        ctx->bindResourceView(SOFTWARE_FILTER_BINDING_SURFACE_INPUT, m_surface[current].view, nullptr);
        ctx->bindResourceView(SOFTWARE_FILTER_BINDING_LIGHTING_OUTPUT, m_filtered[pass & 1].view, nullptr);
        ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, SoftwareFilterShader::getShader());
        ctx->pushConstants(0, sizeof(filterArgs), &filterArgs);
        ctx->dispatch(workgroups.width, workgroups.height, 1);
        lighting = m_filtered[pass & 1].view;
      }
    }

    {
      ScopedGpuProfileZone(ctx, "Software Resolve");
      ctx->bindResourceBuffer(SOFTWARE_LIGHTING_BINDING_CONSTANTS, DxvkBufferSlice(m_constantBuffer));
      ctx->bindResourceView(SOFTWARE_RESOLVE_BINDING_LIGHTING_INPUT, lighting, nullptr);
      ctx->bindResourceView(SOFTWARE_RESOLVE_BINDING_SURFACE_INPUT, m_surface[current].view, nullptr);
      ctx->bindResourceView(SOFTWARE_RESOLVE_BINDING_ALBEDO_INPUT, m_albedo.view, nullptr);
      ctx->bindResourceBuffer(SOFTWARE_RESOLVE_BINDING_PACKED_OUTPUT, DxvkBufferSlice(m_packedBuffer));
      ctx->bindResourceView(SOFTWARE_RESOLVE_BINDING_IMAGE_OUTPUT, m_image.view, nullptr);
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, SoftwareResolveShader::getShader());
      ctx->dispatch(workgroups.width, workgroups.height, 1);
    }

    queueReadback(ctx);
    RtxContext::blitImageHelper(ctx, m_image.image, targetImage, VK_FILTER_LINEAR);

    ONCE(Logger::info(str::format("[RTX info] Software ray tracing: first frame with ", m_scene->getTriangleCount(),
                                  " triangles in ", m_scene->getInstanceCount(), " instances.")));
    m_previousCamera = m_camera;
    endFrame();
  }

  void SoftwareLighting::queueReadback(const Rc<DxvkContext>& ctx) {
    std::lock_guard lock { m_readbackMutex };
    // The oldest buffer is overwritten. If the GPU still works on it, the reader falls behind and this frame is left out.
    Readback& readback = *std::min_element(m_readbacks.begin(), m_readbacks.end(), [](const Readback& a, const Readback& b) {
      return a.info.frame < b.info.frame;
    });
    if (readback.buffer->isInUse(DxvkAccess::Read)) {
      return;
    }

    remixinternal_SoftwareLightingInfo& info = readback.info;
    info.structSize = sizeof(info);
    info.width = m_extent.width;
    info.height = m_extent.height;
    info.frame = m_frame;
    copyTo(info.cameraPosition, m_camera->position);
    copyTo(info.cameraForward, m_camera->forward);
    copyTo(info.cameraRight, m_camera->right);
    copyTo(info.cameraUp, m_camera->up);
    info.triangleCount = m_scene->getTriangleCount();
    info.instanceCount = m_scene->getInstanceCount();
    ctx->copyBuffer(readback.buffer, 0, m_packedBuffer, 0, VkDeviceSize(m_extent.width) * m_extent.height * 2 * sizeof(uint32_t));
  }

  int SoftwareLighting::readLighting(remixinternal_SoftwareLightingInfo* info, void* data, const uint32_t dataSize) {
    if (info == nullptr || info->structSize != sizeof(*info)) {
      return 2;
    }

    std::lock_guard lock { m_readbackMutex };
    const Readback* newest = nullptr;
    for (const Readback& readback : m_readbacks) {
      if (readback.info.frame != 0 && !readback.buffer->isInUse(DxvkAccess::Read)
          && (newest == nullptr || readback.info.frame > newest->info.frame)) {
        newest = &readback;
      }
    }
    if (newest == nullptr) {
      return 1;
    }
    *info = newest->info;
    const size_t size = size_t(info->width) * info->height * 2 * sizeof(uint32_t);
    if (data == nullptr || dataSize < size) {
      return 2;
    }
    std::memcpy(data, newest->buffer->mapPtr(0), size);
    return 0;
  }

  void SoftwareLighting::endFrame() {
    m_camera.reset();
    m_frameLights.clear();
    if (m_scene) {
      m_scene->endFrame();
    }
  }

}
