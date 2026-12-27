#include "rtx_software_lighting.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "dxvk_device.h"
#include "dxvk_scoped_annotation.h"
#include "rtx_camera.h"
#include "rtx_context.h"
#include "rtx_light_manager.h"
#include "rtx_lights.h"
#include "rtx_shader_manager.h"
#include "rtx/pass/software_lighting/software_lighting.h"

#include <rtx_shaders/software_trace.h>
#include <rtx_shaders/software_filter.h>
#include <rtx_shaders/software_resolve.h>
#include <rtx_shaders/software_material.h>
#include <rtx_shaders/software_gain.h>
#include <rtx_shaders/software_exposure.h>
#include <rtx_shaders/software_relight.h>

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
        STRUCTURED_BUFFER(SOFTWARE_TRACE_BINDING_MATERIALS)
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

    class SoftwareMaterialShader : public ManagedShader {
      SHADER_SOURCE(SoftwareMaterialShader, VK_SHADER_STAGE_COMPUTE_BIT, software_material)

      PUSH_CONSTANTS(SoftwareMaterialArgs)

      BEGIN_PARAMETER()
        TEXTURE2D(SOFTWARE_MATERIAL_BINDING_COLOR_INPUT)
        RW_STRUCTURED_BUFFER(SOFTWARE_MATERIAL_BINDING_MATERIALS_OUTPUT)
      END_PARAMETER()
    };

    class SoftwareGainShader : public ManagedShader {
      SHADER_SOURCE(SoftwareGainShader, VK_SHADER_STAGE_COMPUTE_BIT, software_gain)

      BEGIN_PARAMETER()
        CONSTANT_BUFFER(SOFTWARE_LIGHTING_BINDING_CONSTANTS)
        TEXTURE2D(SOFTWARE_GAIN_BINDING_SURFACE_INPUT)
        TEXTURE2D(SOFTWARE_GAIN_BINDING_ALBEDO_INPUT)
        TEXTURE2D(SOFTWARE_GAIN_BINDING_GAME_INPUT)
        RW_TEXTURE2D(SOFTWARE_GAIN_BINDING_GAIN_OUTPUT)
      END_PARAMETER()
    };

    class SoftwareExposureShader : public ManagedShader {
      SHADER_SOURCE(SoftwareExposureShader, VK_SHADER_STAGE_COMPUTE_BIT, software_exposure)

      PUSH_CONSTANTS(SoftwareRelightArgs)

      BEGIN_PARAMETER()
        CONSTANT_BUFFER(SOFTWARE_LIGHTING_BINDING_CONSTANTS)
        TEXTURE2D(SOFTWARE_EXPOSURE_BINDING_GAIN_INPUT)
        TEXTURE2D(SOFTWARE_EXPOSURE_BINDING_LIGHTING_INPUT)
        TEXTURE2D(SOFTWARE_EXPOSURE_BINDING_SURFACE_INPUT)
        RW_STRUCTURED_BUFFER(SOFTWARE_EXPOSURE_BINDING_EXPOSURE_OUTPUT)
      END_PARAMETER()
    };

    class SoftwareRelightShader : public ManagedShader {
      SHADER_SOURCE(SoftwareRelightShader, VK_SHADER_STAGE_COMPUTE_BIT, software_relight)

      PUSH_CONSTANTS(SoftwareRelightArgs)

      BEGIN_PARAMETER()
        CONSTANT_BUFFER(SOFTWARE_LIGHTING_BINDING_CONSTANTS)
        TEXTURE2D(SOFTWARE_RELIGHT_BINDING_GAIN_INPUT)
        TEXTURE2D(SOFTWARE_RELIGHT_BINDING_LIGHTING_INPUT)
        TEXTURE2D(SOFTWARE_RELIGHT_BINDING_SURFACE_INPUT)
        TEXTURE2D(SOFTWARE_RELIGHT_BINDING_GAME_INPUT)
        STRUCTURED_BUFFER(SOFTWARE_RELIGHT_BINDING_EXPOSURE_INPUT)
        RW_TEXTURE2D(SOFTWARE_RELIGHT_BINDING_IMAGE_OUTPUT)
      END_PARAMETER()
    };

    softwareRt::Transform toSoftwareTransform(const Matrix4& matrix) {
      softwareRt::Transform result;
      for (uint32_t row = 0; row < 3; row++) {
        for (uint32_t column = 0; column < 4; column++) {
          result.rows[row][column] = matrix[column][row];
        }
      }
      return result;
    }

    // Returns false for draws without triangles.
    bool getTopology(const VkPrimitiveTopology topology, softwareRt::DrawSource::Topology& result) {
      switch (topology) {
      case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST: result = softwareRt::DrawSource::Topology::List; return true;
      case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP: result = softwareRt::DrawSource::Topology::Strip; return true;
      case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: result = softwareRt::DrawSource::Topology::Fan; return true;
      default: return false;
      }
    }

    // Reads a draw whose buffers the CPU can see. The result is empty for other draws.
    std::vector<softwareRt::Triangle> readDraw(const RasterGeometry& geometry) {
      const RasterBuffer& positions = geometry.positionBuffer;
      if (!positions.defined() || positions.mapPtr() == nullptr || positions.length() <= positions.offsetFromSlice()
          || (positions.vertexFormat() != VK_FORMAT_R32G32B32_SFLOAT && positions.vertexFormat() != VK_FORMAT_R32G32B32A32_SFLOAT)) {
        return {};
      }

      softwareRt::DrawSource source;
      if (!getTopology(geometry.topology, source.topology)) {
        return {};
      }
      source.positions = positions.mapPtr(positions.offsetFromSlice());
      source.positionSize = positions.length() - positions.offsetFromSlice();
      source.stride = positions.stride();
      source.vertexCount = geometry.vertexCount;

      const RasterBuffer& indices = geometry.indexBuffer;
      if (geometry.indexCount > 0) {
        if (!indices.defined() || indices.mapPtr() == nullptr || indices.length() <= indices.offsetFromSlice()) {
          return {};
        }
        source.indices = indices.mapPtr(indices.offsetFromSlice());
        source.indexSize = indices.length() - indices.offsetFromSlice();
        source.indexCount = geometry.indexCount;
        source.hasWideIndices = indices.indexType() == VK_INDEX_TYPE_UINT32;
      }
      return softwareRt::readTriangles(source);
    }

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
    m_materialBuffer = nullptr;
    m_exposureBuffer = nullptr;
    m_pendingMaterials.clear();
    m_capturedDraws.clear();
    m_capturedFrames = {};
    for (uint32_t i = 0; i < 2; i++) {
      m_lighting[i].reset();
      m_surface[i].reset();
      m_filtered[i].reset();
      m_gain[i].reset();
    }
    m_gameImage.reset();
    m_relitImage.reset();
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

  bool SoftwareLighting::setMesh(const uint64_t id, softwareRt::Mesh&& mesh) {
    createScene();
    if (!m_scene->setMesh(id, std::move(mesh))) {
      ONCE(Logger::warn(str::format("[RTX info] Software ray tracing: the scene is full at ", m_scene->getTriangleCount(),
                                    " triangles, so some meshes are missing. rtx.softwareLighting.maxTriangles raises the limit.")));
      return false;
    }
    return true;
  }

  void SoftwareLighting::createScene() {
    if (!m_scene) {
      // Leaves hold up to four triangles, and trees of real meshes stay well below one node for two triangles.
      m_scene.emplace(std::max(maxTriangles(), 1024u), std::max(maxTriangles(), 1024u) * 3 / 4);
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

  uint32_t SoftwareLighting::getGameMaterial(const DrawCallState& draw) {
    DxvkImageView* const view = draw.getMaterialData().getColorTexture().getImageView();
    if (view == nullptr || view->info().type != VK_IMAGE_VIEW_TYPE_2D || (view->info().usage & VK_IMAGE_USAGE_SAMPLED_BIT) == 0) {
      return 0;
    }
    const uint64_t id = draw.getMaterialData().getColorTexture().getImageHash();
    const auto found = m_gameMaterials.find(id);
    if (found != m_gameMaterials.end()) {
      return found->second;
    }
    const uint32_t index = static_cast<uint32_t>(m_gameMaterials.size()) + 1;
    if (index >= SOFTWARE_LIGHTING_MAX_MATERIALS) {
      ONCE(Logger::warn("[RTX info] Software ray tracing: the game uses more textures than expected, so some surfaces are traced as white."));
      return 0;
    }
    m_gameMaterials.emplace(id, index);
    m_pendingMaterials.push_back({ index, view });
    return index;
  }

  void SoftwareLighting::addGameDraw(const DrawCallState& draw) {
    ScopedCpuProfileZone();
    // What does not cover a surface completely, moves with bones or lies on another surface stays part of the game's picture
    // only. As a solid mesh it would cast wrong shadows.
    const LegacyMaterialData& material = draw.getMaterialData();
    const bool isLeftOut = (draw.usesVertexShader && draw.softwareCaptureRound == 0) || draw.isDrawingToRaytracedRenderTarget || !draw.zWriteEnable
      || material.blendMode.enableBlending || material.alphaTestEnabled || draw.getSkinningState().numBones > 0
      || draw.cameraType != CameraType::Main
      || draw.testCategoryFlags(InstanceCategories::Sky, InstanceCategories::Ignore, InstanceCategories::Hidden,
                                InstanceCategories::WorldUI, InstanceCategories::WorldMatte, InstanceCategories::Particle,
                                InstanceCategories::Beam, InstanceCategories::DecalStatic, InstanceCategories::DecalDynamic);
    if (isLeftOut) {
      return;
    }

    if (draw.usesVertexShader) {
      addCapturedDraw(draw);
      return;
    }

    const RasterGeometry& geometry = draw.getGeometryData();
    const uint64_t id = geometry.getHashForRule<rules::FullGeometryHash>();
    GameMesh& mesh = m_gameMeshes.try_emplace(id, GameMesh { m_gameFrame, m_gameFrame }).first->second;
    mesh.lastFrame = m_gameFrame;
    if (!mesh.isInScene) {
      // Meshes that the game changes in every frame have a new hash each time, so they never get this far.
      if (mesh.isRejected || mesh.firstFrame == m_gameFrame || m_newGameTriangles >= kMaxNewTrianglesPerFrame) {
        return;
      }
      const std::vector<softwareRt::Triangle> triangles = readDraw(geometry);
      m_newGameTriangles += static_cast<uint32_t>(triangles.size());
      mesh.isInScene = !triangles.empty() && setMesh(id, softwareRt::buildMesh(triangles));
      mesh.isRejected = !mesh.isInScene;
      if (mesh.isRejected) {
        return;
      }
    }
    m_gameInstanceCount++;
    m_scene->addFrameInstance(id, toSoftwareTransform(draw.getTransformData().objectToWorld), getGameMaterial(draw));
  }

  void SoftwareLighting::startGameLights() {
    m_hasNewGameLights = true;
  }

  void SoftwareLighting::addGameLight(const uint64_t id, const RtLight& light) {
    Light result;
    result.radiance = light.getRadiance();
    switch (light.getType()) {
    case RtLightType::Sphere:
      result.positionOrDirection = light.getPosition();
      result.radius = light.getSphereLight().getRadius();
      break;
    case RtLightType::Distant:
      result.isDistant = true;
      result.positionOrDirection = light.getDirection();
      result.radius = std::clamp(light.getDistantLight().getHalfAngle(), 1e-4f, 1.5f);
      {
        // The conversion gives every directional light the same radiance, however small its disk is, and leaves the rest to
        // the exposure. Here the sky has a fixed brightness, so the light is scaled by what a surface receives from it.
        const float intensity = LightManager::lightConversionDistantLightFixedIntensity();
        const float sine = std::sin(result.radius);
        result.radiance = intensity > 0.0f ? result.radiance * (gameSunlight() / (intensity * sine * sine)) : Vector3(0.0f);
      }
      break;
    default:
      return;
    }
    m_newGameLights[id] = result;
  }

  void SoftwareLighting::setGameCamera(const RtCamera& camera) {
    // A camera of the Remix API was set on purpose, so it comes first.
    if (!m_camera) {
      setCamera(Matrix4(camera.getWorldToView(false)), Matrix4(camera.getViewToProjection()));
      m_isGameCamera = m_camera.has_value();
    }
  }

  void SoftwareLighting::removeUnusedGameMeshes() {
    constexpr uint32_t kKeptFrameCount = 600;
    if (m_gameFrame % 64 != 0) {
      return;
    }
    bool hasRemoved = false;
    for (auto it = m_gameMeshes.begin(); it != m_gameMeshes.end();) {
      if (m_gameFrame - it->second.lastFrame > (it->second.isInScene ? kKeptFrameCount : 2)) {
        if (it->second.isInScene) {
          removeMesh(it->first);
          hasRemoved = true;
        }
        it = m_gameMeshes.erase(it);
      } else {
        ++it;
      }
    }
    if (hasRemoved) {
      for (auto& [id, mesh] : m_gameMeshes) {
        mesh.isRejected = false;
      }
    }
  }

  void SoftwareLighting::addCapturedDraw(const DrawCallState& draw) {
    const RasterGeometry& geometry = draw.getGeometryData();
    const RasterBuffer& vertices = geometry.positionBuffer;
    const RasterBuffer& indices = geometry.indexBuffer;
    m_captureRound = draw.softwareCaptureRound;
    const VkDeviceSize size = VkDeviceSize(geometry.vertexCount) * vertices.stride();
    softwareRt::DrawSource::Topology topology;
    if (!vertices.defined() || size == 0 || size > vertices.length() || m_capturedSize + size > kCapturedFrameSize
        || !getTopology(geometry.topology, topology)) {
      return;
    }

    createScene();
    CapturedDraw captured = {};
    if (geometry.indexCount > 0) {
      captured.indexType = indices.indexType();
      const size_t indexSize = size_t(geometry.indexCount) * (captured.indexType == VK_INDEX_TYPE_UINT32 ? sizeof(uint32_t) : sizeof(uint16_t));
      if (!indices.defined() || indices.mapPtr() == nullptr || indices.offsetFromSlice() + indexSize > indices.length()) {
        return;
      }
      const uint8_t* data = static_cast<const uint8_t*>(indices.mapPtr(indices.offsetFromSlice()));
      captured.indices.assign(data, data + indexSize);
    }
    // The constants of the shader are not part of the shape, because they change with the camera.
    const uint64_t shape[3] = { geometry.hashes[HashComponents::VertexPosition], geometry.hashes[HashComponents::Indices], geometry.vertexCount };
    captured.shape = XXH3_64bits(shape, sizeof(shape));
    captured.round = draw.softwareCaptureRound;
    captured.material = getGameMaterial(draw);
    captured.topology = geometry.topology;
    captured.vertexCount = geometry.vertexCount;
    captured.stride = vertices.stride();
    captured.indexCount = geometry.indexCount;
    captured.objectToWorld = toSoftwareTransform(draw.getTransformData().objectToWorld);
    captured.vertices = DxvkBufferSlice(vertices.buffer(), vertices.offset(), size);
    captured.offset = m_capturedSize;
    m_capturedSize += size;
    m_capturedDraws.push_back(std::move(captured));
  }

  void SoftwareLighting::copyCapturedDraws(const Rc<DxvkContext>& ctx) {
    if (m_capturedDraws.empty()) {
      return;
    }
    const auto frame = std::find_if(m_capturedFrames.begin(), m_capturedFrames.end(), [](const CapturedFrame& candidate) {
      return candidate.draws.empty();
    });
    if (frame == m_capturedFrames.end()) {
      return;
    }
    if (frame->buffer == nullptr) {
      DxvkBufferCreateInfo info;
      info.size = kCapturedFrameSize;
      info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
      info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
      frame->buffer = m_device->createBuffer(info, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                             DxvkMemoryStats::Category::RTXBuffer, "software lighting captured vertices");
    }
    ctx->emitMemoryBarrier(0, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    for (CapturedDraw& draw : m_capturedDraws) {
      ctx->copyBuffer(frame->buffer, draw.offset, draw.vertices.buffer(), draw.vertices.offset(), draw.vertices.length());
      draw.vertices = DxvkBufferSlice();
    }
    frame->draws = std::move(m_capturedDraws);
    frame->cameraPosition = m_camera->position;
    frame->frame = m_gameFrame;
    m_capturedDraws.clear();
  }

  void SoftwareLighting::readCapturedDraws() {
    for (CapturedFrame& frame : m_capturedFrames) {
      if (frame.draws.empty() || frame.frame == m_gameFrame || frame.buffer->isInUse(DxvkAccess::Read)) {
        continue;
      }
      ScopedCpuProfileZone();
      const float cameraPosition[3] = { frame.cameraPosition.x, frame.cameraPosition.y, frame.cameraPosition.z };
      // Draws beyond the limit come again in the next round.
      for (size_t i = 0; i < frame.draws.size() && m_newGameTriangles < kMaxNewTrianglesPerFrame; i++) {
        const CapturedDraw& draw = frame.draws[i];
        softwareRt::DrawSource source;
        getTopology(draw.topology, source.topology);
        source.positions = frame.buffer->mapPtr(draw.offset);
        source.positionSize = size_t(draw.vertexCount) * draw.stride;
        source.stride = draw.stride;
        source.vertexCount = draw.vertexCount;
        source.indices = draw.indices.empty() ? nullptr : draw.indices.data();
        source.indexSize = draw.indices.size();
        source.indexCount = draw.indexCount;
        source.hasWideIndices = draw.indexType == VK_INDEX_TYPE_UINT32;
        std::vector<softwareRt::Triangle> triangles = softwareRt::readTriangles(source);
        const softwareRt::Bounds bounds = softwareRt::transformTriangles(triangles, draw.objectToWorld);
        if (const auto place = m_places.report(draw.shape, draw.round, bounds, cameraPosition)) {
          m_newGameTriangles += static_cast<uint32_t>(triangles.size());
          const Vector3 middle((bounds.min[0] + bounds.max[0]) * 0.5f, (bounds.min[1] + bounds.max[1]) * 0.5f, (bounds.min[2] + bounds.max[2]) * 0.5f);
          addPlace(draw, *place, std::move(triangles), length(middle - frame.cameraPosition), frame.cameraPosition);
        }
      }
      frame.draws.clear();
    }

    if (m_captureRound == 0) {
      return;
    }
    softwareRt::PlaceTracker::View view;
    for (uint32_t i = 0; i < 4; i++) {
      view.clipX[i] = m_camera->clipX[i];
      view.clipY[i] = m_camera->clipY[i];
      view.clipW[i] = m_camera->clipW[i];
    }
    for (const uint64_t place : m_places.endFrame(m_captureRound, view)) {
      removePlace(place);
    }
  }

  void SoftwareLighting::addPlace(const CapturedDraw& draw, const uint64_t place, std::vector<softwareRt::Triangle>&& triangles,
                                  const float distance, const Vector3& cameraPosition) {
    // Nearer geometry matters more, so it takes the space of what is farther away.
    const uint32_t limit = std::max(maxTriangles(), 1024u);
    const float camera[3] = { cameraPosition.x, cameraPosition.y, cameraPosition.z };
    while (m_scene->getTriangleCount() + triangles.size() > limit) {
      const auto farthest = m_places.removeFarthest(camera, distance);
      if (!farthest) {
        break;
      }
      removePlace(*farthest);
    }
    if (triangles.empty() || !setMesh(place, softwareRt::buildMesh(triangles))) {
      m_places.reject(place, draw.round);
      return;
    }
    m_scene->setInstance(place, place, softwareRt::Transform(), draw.material);
  }

  void SoftwareLighting::removePlace(const uint64_t place) {
    m_scene->removeInstance(place);
    m_scene->removeMesh(place);
  }

  void SoftwareLighting::averageMaterials(const Rc<DxvkContext>& ctx) {
    ScopedGpuProfileZone(ctx, "Software Materials");
    // A level load brings hundreds of textures, which are spread over some frames.
    constexpr size_t kMaxPerFrame = 64;
    const size_t count = std::min(m_pendingMaterials.size(), kMaxPerFrame);
    for (size_t i = 0; i < count; i++) {
      const PendingMaterial& pending = m_pendingMaterials[i];
      SoftwareMaterialArgs args = {};
      args.material = pending.index;
      args.isGammaEncoded = imageFormatInfo(pending.view->info().format)->flags.test(DxvkFormatFlag::ColorSpaceSrgb) ? 0 : 1;
      ctx->bindResourceView(SOFTWARE_MATERIAL_BINDING_COLOR_INPUT, pending.view, nullptr);
      ctx->bindResourceBuffer(SOFTWARE_MATERIAL_BINDING_MATERIALS_OUTPUT, DxvkBufferSlice(m_materialBuffer));
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, SoftwareMaterialShader::getShader());
      ctx->pushConstants(0, sizeof(args), &args);
      ctx->dispatch(1, 1, 1);
    }
    m_pendingMaterials.erase(m_pendingMaterials.begin(), m_pendingMaterials.begin() + count);
  }

  void SoftwareLighting::relight(const Rc<DxvkContext>& context, const Rc<DxvkImageView>& lighting, const uint32_t current,
                                 const Rc<DxvkImage>& targetImage) {
    Rc<DxvkContext> ctx = context;
    ScopedGpuProfileZone(ctx, "Software Relight");
    const VkExtent3D targetExtent = targetImage->info().extent;
    if (m_gameImage.image == nullptr || m_gameImage.image->info().extent.width != targetExtent.width
        || m_gameImage.image->info().extent.height != targetExtent.height) {
      m_gameImage = Resources::createImageResource(ctx, "software lighting game image", targetExtent, VK_FORMAT_R8G8B8A8_UNORM);
      m_relitImage = Resources::createImageResource(ctx, "software lighting relit image", targetExtent, VK_FORMAT_R8G8B8A8_UNORM);
    }
    RtxContext::blitImageHelper(ctx, targetImage, m_gameImage.image, VK_FILTER_NEAREST);

    const auto getWorkgroups = [](const VkExtent3D& extent) {
      return util::computeBlockCount(extent, VkExtent3D { SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, 1 });
    };
    const VkExtent3D workgroups = getWorkgroups(m_extent);
    const DxvkBufferSlice constants(m_constantBuffer);

    ctx->bindResourceBuffer(SOFTWARE_LIGHTING_BINDING_CONSTANTS, constants);
    ctx->bindResourceView(SOFTWARE_GAIN_BINDING_SURFACE_INPUT, m_surface[current].view, nullptr);
    ctx->bindResourceView(SOFTWARE_GAIN_BINDING_ALBEDO_INPUT, m_albedo.view, nullptr);
    ctx->bindResourceView(SOFTWARE_GAIN_BINDING_GAME_INPUT, m_gameImage.view, nullptr);
    ctx->bindResourceView(SOFTWARE_GAIN_BINDING_GAIN_OUTPUT, m_gain[0].view, nullptr);
    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, SoftwareGainShader::getShader());
    ctx->dispatch(workgroups.width, workgroups.height, 1);

    // Textures repeat over distances that four passes, 30 pixels to each side, mostly cover.
    constexpr uint32_t kPassCount = 4;
    for (uint32_t pass = 0; pass < kPassCount; pass++) {
      SoftwareFilterArgs args = {};
      args.stepSize = 1u << pass;
      ctx->bindResourceBuffer(SOFTWARE_LIGHTING_BINDING_CONSTANTS, constants);
      ctx->bindResourceView(SOFTWARE_FILTER_BINDING_LIGHTING_INPUT, m_gain[pass & 1].view, nullptr);
      ctx->bindResourceView(SOFTWARE_FILTER_BINDING_SURFACE_INPUT, m_surface[current].view, nullptr);
      ctx->bindResourceView(SOFTWARE_FILTER_BINDING_LIGHTING_OUTPUT, m_gain[(pass & 1) ^ 1].view, nullptr);
      ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, SoftwareFilterShader::getShader());
      ctx->pushConstants(0, sizeof(args), &args);
      ctx->dispatch(workgroups.width, workgroups.height, 1);
    }
    const Rc<DxvkImageView>& gain = m_gain[kPassCount & 1].view;

    SoftwareRelightArgs args = {};
    args.strength = std::clamp(relightStrength(), 0.0f, 1.0f);
    args.maxGain = std::clamp(relightRange(), 0.0f, 6.0f);
    args.isExposureValid = m_isExposureValid ? 1 : 0;
    m_isExposureValid = true;

    ctx->bindResourceBuffer(SOFTWARE_LIGHTING_BINDING_CONSTANTS, constants);
    ctx->bindResourceView(SOFTWARE_EXPOSURE_BINDING_GAIN_INPUT, gain, nullptr);
    ctx->bindResourceView(SOFTWARE_EXPOSURE_BINDING_LIGHTING_INPUT, lighting, nullptr);
    ctx->bindResourceView(SOFTWARE_EXPOSURE_BINDING_SURFACE_INPUT, m_surface[current].view, nullptr);
    ctx->bindResourceBuffer(SOFTWARE_EXPOSURE_BINDING_EXPOSURE_OUTPUT, DxvkBufferSlice(m_exposureBuffer));
    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, SoftwareExposureShader::getShader());
    ctx->pushConstants(0, sizeof(args), &args);
    ctx->dispatch(1, 1, 1);

    const VkExtent3D targetWorkgroups = getWorkgroups(targetExtent);
    ctx->bindResourceBuffer(SOFTWARE_LIGHTING_BINDING_CONSTANTS, constants);
    ctx->bindResourceView(SOFTWARE_RELIGHT_BINDING_GAIN_INPUT, gain, nullptr);
    ctx->bindResourceView(SOFTWARE_RELIGHT_BINDING_LIGHTING_INPUT, lighting, nullptr);
    ctx->bindResourceView(SOFTWARE_RELIGHT_BINDING_SURFACE_INPUT, m_surface[current].view, nullptr);
    ctx->bindResourceView(SOFTWARE_RELIGHT_BINDING_GAME_INPUT, m_gameImage.view, nullptr);
    ctx->bindResourceBuffer(SOFTWARE_RELIGHT_BINDING_EXPOSURE_INPUT, DxvkBufferSlice(m_exposureBuffer));
    ctx->bindResourceView(SOFTWARE_RELIGHT_BINDING_IMAGE_OUTPUT, m_relitImage.view, nullptr);
    ctx->bindShader(VK_SHADER_STAGE_COMPUTE_BIT, SoftwareRelightShader::getShader());
    ctx->pushConstants(0, sizeof(args), &args);
    ctx->dispatch(targetWorkgroups.width, targetWorkgroups.height, 1);
    RtxContext::blitImageHelper(ctx, m_relitImage.image, targetImage, VK_FILTER_NEAREST);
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
    m_isGameCamera = false;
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
    m_materialBuffer = createGpuBuffer(m_device, SOFTWARE_LIGHTING_MAX_MATERIALS * sizeof(vec4),
                                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "software lighting materials");
    m_exposureBuffer = createGpuBuffer(m_device, sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "software lighting exposure");
  }

  void SoftwareLighting::createImages(Rc<DxvkContext> ctx, const VkExtent3D& extent) {
    for (uint32_t i = 0; i < 2; i++) {
      m_lighting[i] = Resources::createImageResource(ctx, "software lighting", extent, VK_FORMAT_R16G16B16A16_SFLOAT);
      m_surface[i] = Resources::createImageResource(ctx, "software lighting surface", extent, VK_FORMAT_R32G32B32A32_UINT);
      m_filtered[i] = Resources::createImageResource(ctx, "software lighting filtered", extent, VK_FORMAT_R16G16B16A16_SFLOAT);
      m_gain[i] = Resources::createImageResource(ctx, "software lighting gain", extent, VK_FORMAT_R16G16B16A16_SFLOAT);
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
    for (const auto& [id, light] : m_gameLights) {
      addLight(light);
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

  bool SoftwareLighting::dispatch(RtxContext* rtxContext, const Rc<DxvkImage>& targetImage) {
    if (!m_camera || !m_scene || targetImage == nullptr
        || (m_isGameCamera && m_gameInstanceCount == 0 && m_capturedDraws.empty() && m_places.getPlaceCount() == 0)) {
      endFrame();
      return false;
    }
    if (m_isGameCamera && targetImage->info().sampleCount != VK_SAMPLE_COUNT_1_BIT) {
      ONCE(Logger::warn("[RTX info] Software ray tracing: the picture of the game is multisampled up to its end, so it cannot get traced light."));
      endFrame();
      return false;
    }

    const Rc<RtxContext> ctx = rtxContext;
    ScopedGpuProfileZone(ctx, "Software Lighting");

    const VkExtent3D targetExtent = targetImage->info().extent;
    VkExtent3D extent = { 0, std::clamp(height(), 16u, std::max(targetExtent.height, 16u)), 1 };
    extent.width = std::max(static_cast<uint32_t>(std::lround(double(extent.height) * targetExtent.width / targetExtent.height)), 16u);
    const bool isResized = m_extent.width != extent.width || m_extent.height != extent.height;
    if (m_nodeBuffer == nullptr) {
      createBuffers();
      const std::vector<vec4> white(SOFTWARE_LIGHTING_MAX_MATERIALS, vec4(1.0f, 1.0f, 1.0f, 1.0f));
      ctx->writeToBuffer(m_materialBuffer, 0, white.size() * sizeof(vec4), white.data());
    }
    if (isResized) {
      createImages(ctx, extent);
    }

    if (m_isGameCamera) {
      readCapturedDraws();
      copyCapturedDraws(ctx);
    }
    m_frame++;
    uploadScene(ctx);
    uploadConstants(ctx, !isResized && m_previousCamera.has_value());

    ctx->setPushConstantBank(DxvkPushConstantBank::RTX);
    const VkExtent3D workgroups = util::computeBlockCount(
      extent, VkExtent3D { SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, SOFTWARE_LIGHTING_THREAD_GROUP_SIZE, 1 });
    if (!m_pendingMaterials.empty()) {
      averageMaterials(ctx);
    }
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
      ctx->bindResourceBuffer(SOFTWARE_TRACE_BINDING_MATERIALS, DxvkBufferSlice(m_materialBuffer));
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
    if (m_isGameCamera) {
      relight(ctx, lighting, current, targetImage);
    } else {
      RtxContext::blitImageHelper(ctx, m_image.image, targetImage, VK_FILTER_LINEAR);
    }

    ONCE(Logger::info(str::format("[RTX info] Software ray tracing: first frame with ", m_scene->getTriangleCount(),
                                  " triangles in ", m_scene->getInstanceCount(), " instances.")));
    m_previousCamera = m_camera;
    endFrame();
    return true;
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
    m_isGameCamera = false;
    if (m_hasNewGameLights) {
      m_gameLights = std::move(m_newGameLights);
      m_newGameLights.clear();
      m_hasNewGameLights = false;
    }
    m_newGameTriangles = 0;
    m_gameInstanceCount = 0;
    m_capturedDraws.clear();
    m_capturedSize = 0;
    m_gameFrame++;
    removeUnusedGameMeshes();
    m_frameLights.clear();
    if (m_scene) {
      m_scene->endFrame();
    }
  }

}
