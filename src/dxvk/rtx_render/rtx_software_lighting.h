#pragma once

#include "dxvk_include.h"
#include "dxvk_context.h"
#include "rtx_options.h"
#include "rtx_resources.h"
#include "rtx_software_lighting_api.h"
#include "rtx_software_capture.h"
#include "rtx_software_scene.h"

#include <array>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace dxvk {

  class DxvkDevice;
  class RtCamera;
  class RtxContext;
  struct DrawCallState;
  struct RtLight;

  // Path traces the scene in compute shaders, on GPUs without ray tracing hardware.
  // Everything runs on the command stream thread, except for the functions that say otherwise.
  class SoftwareLighting : public CommonDeviceObject {
  public:
    struct Material {
      Vector3 albedo = Vector3(1.0f);
      Vector3 emissiveColor = Vector3(0.0f);
      float emissiveIntensity = 0.0f;
    };

    struct Light {
      // A distant light has a direction that it shines in, any other light a position.
      bool isDistant = false;
      Vector3 positionOrDirection = Vector3(0.0f);
      // For a distant light, the angular radius in radians.
      float radius = 0.0f;
      Vector3 radiance = Vector3(0.0f);
    };

    explicit SoftwareLighting(DxvkDevice* device);

    void onDestroy() override;

    // These two may be called from any thread.
    void setMaterial(uint64_t id, const Material& material);
    Material getMaterial(uint64_t id) const;

    // Returns false when the scene is full.
    bool setMesh(uint64_t id, softwareRt::Mesh&& mesh);
    void removeMesh(uint64_t id);
    void setInstance(uint64_t id, uint64_t mesh, const softwareRt::Transform& transform);
    void removeInstance(uint64_t id);
    void addFrameInstance(uint64_t mesh, const softwareRt::Transform& transform);

    // A light shines when it is retained, or in the frames it was added to.
    void setLight(uint64_t id, const Light& light, bool isRetained);
    void removeLight(uint64_t id, bool isRetained);
    void addFrameLight(uint64_t id);

    // Draws and lights of a D3D9 game. A mesh joins the scene once it was drawn in two frames. What is drawn in a frame is
    // traced in that frame. The lights stay until the game sets others.
    void addGameDraw(const DrawCallState& draw);
    // Called each time the game changes its lights, before those that are on now are added. There may be none.
    void startGameLights();
    void addGameLight(uint64_t id, const RtLight& light);
    void setGameCamera(const RtCamera& camera);

    // Matrices apply to column vectors. Without a camera, the frame is not traced.
    void setCamera(const Matrix4& worldToView, const Matrix4& viewToProjection);

    // Traces the frame. With the camera of the Remix API, the traced picture replaces the target image. With the camera of a
    // game, the target image holds the picture the game drew, and gets the traced light.
    // Returns false and changes nothing in a frame without a camera.
    bool dispatch(RtxContext* ctx, const Rc<DxvkImage>& targetImage);

    // See rtx_software_lighting_api.h. May be called from any thread.
    int readLighting(remixinternal_SoftwareLightingInfo* info, void* data, uint32_t dataSize);

    RTX_OPTION_ENV("rtx.softwareLighting", bool, allocateHardwareTargets, true, "DXVK_SOFTWARE_LIGHTING_HARDWARE_TARGETS",
                   "Whether the render targets of the hardware path are created on a GPU without ray tracing hardware. Drawing through D3D9 needs some of them.\n"
                   "A host that only uses the Remix API can turn this off to save video memory. Read when the resolution changes.");

  private:
    struct Camera {
      Vector3 position;
      Vector3 forward;
      Vector3 right;
      Vector3 up;
      Vector4 clipX;
      Vector4 clipY;
      Vector4 clipW;
    };

    struct Readback {
      Rc<DxvkBuffer> buffer;
      remixinternal_SoftwareLightingInfo info = {};
    };

    struct GameMesh {
      uint32_t firstFrame;
      uint32_t lastFrame;
      bool isInScene = false;
      // The scene had no place, or the draw had no triangles.
      bool isRejected = false;
    };

    struct PendingMaterial {
      uint32_t index;
      Rc<DxvkImageView> view;
    };

    // A draw whose vertices come from a vertex shader.
    struct CapturedDraw {
      uint64_t shape;
      uint32_t round;
      uint32_t material;
      VkPrimitiveTopology topology;
      uint32_t vertexCount;
      uint32_t stride;
      uint32_t indexCount;
      VkIndexType indexType;
      std::vector<uint8_t> indices;
      softwareRt::Transform objectToWorld;
      DxvkBufferSlice vertices;
      VkDeviceSize offset;
    };

    // The vertices of a frame on their way to the CPU.
    struct CapturedFrame {
      Rc<DxvkBuffer> buffer;
      std::vector<CapturedDraw> draws;
      Vector3 cameraPosition;
      uint32_t frame = 0;
    };

    static constexpr uint32_t kReadbackCount = 3;
    static constexpr VkDeviceSize kCapturedFrameSize = 4 << 20;
    // Building trees for more triangles than this takes too long for one frame, so the rest waits for the next ones.
    static constexpr uint32_t kMaxNewTrianglesPerFrame = 30000;

    void createBuffers();
    void createImages(Rc<DxvkContext> ctx, const VkExtent3D& extent);
    void createScene();
    uint32_t getGameMaterial(const DrawCallState& draw);
    void removeUnusedGameMeshes();
    void addCapturedDraw(const DrawCallState& draw);
    void copyCapturedDraws(const Rc<DxvkContext>& ctx);
    void readCapturedDraws();
    void addPlace(const CapturedDraw& draw, uint64_t place, std::vector<softwareRt::Triangle>&& triangles, float distance, const Vector3& cameraPosition);
    void removePlace(uint64_t place);
    void averageMaterials(const Rc<DxvkContext>& ctx);
    void relight(const Rc<DxvkContext>& ctx, const Rc<DxvkImageView>& lighting, uint32_t current, const Rc<DxvkImage>& targetImage);
    void uploadScene(const Rc<DxvkContext>& ctx);
    void uploadConstants(const Rc<DxvkContext>& ctx, bool isHistoryValid);
    void queueReadback(const Rc<DxvkContext>& ctx);
    void endFrame();

    mutable std::mutex m_materialMutex;
    std::unordered_map<uint64_t, Material> m_materials;

    std::optional<softwareRt::Scene> m_scene;
    std::unordered_map<uint64_t, Light> m_lights;
    std::unordered_map<uint64_t, Light> m_retainedLights;
    std::vector<uint64_t> m_frameLights;
    std::optional<Camera> m_camera;
    std::optional<Camera> m_previousCamera;
    bool m_isGameCamera = false;

    std::unordered_map<uint64_t, GameMesh> m_gameMeshes;
    std::unordered_map<uint64_t, uint32_t> m_gameMaterials;
    std::vector<PendingMaterial> m_pendingMaterials;
    std::unordered_map<uint64_t, Light> m_gameLights;
    std::unordered_map<uint64_t, Light> m_newGameLights;
    bool m_hasNewGameLights = false;
    uint32_t m_newGameTriangles = 0;
    uint32_t m_gameInstanceCount = 0;
    softwareRt::PlaceTracker m_places;
    std::vector<CapturedDraw> m_capturedDraws;
    VkDeviceSize m_capturedSize = 0;
    uint32_t m_captureRound = 0;
    std::array<CapturedFrame, kReadbackCount + 1> m_capturedFrames;
    // Counts frames of the game, while m_frame only counts traced ones.
    uint32_t m_gameFrame = 1;

    Rc<DxvkBuffer> m_nodeBuffer;
    Rc<DxvkBuffer> m_triangleBuffer;
    Rc<DxvkBuffer> m_instanceBuffer;
    Rc<DxvkBuffer> m_constantBuffer;
    Rc<DxvkBuffer> m_packedBuffer;
    Rc<DxvkBuffer> m_materialBuffer;
    Rc<DxvkBuffer> m_exposureBuffer;
    bool m_isExposureValid = false;

    VkExtent3D m_extent = { 0, 0, 0 };
    std::array<Resources::Resource, 2> m_lighting;
    std::array<Resources::Resource, 2> m_surface;
    std::array<Resources::Resource, 2> m_filtered;
    Resources::Resource m_albedo;
    Resources::Resource m_image;
    std::array<Resources::Resource, 2> m_gain;
    Resources::Resource m_gameImage;
    Resources::Resource m_relitImage;

    std::mutex m_readbackMutex;
    std::array<Readback, kReadbackCount> m_readbacks;

    uint32_t m_frame = 0;

    RTX_OPTION("rtx.softwareLighting", uint32_t, height, 360,
               "Height in pixels at which light is traced without ray tracing hardware. It is never larger than the picture. The cost grows with its square.");
    RTX_OPTION("rtx.softwareLighting", uint32_t, bounceCount, 2,
               "How many surfaces a path visits after the visible one, from 1 to 8. More bounces light up places that the sky and lamps do not reach directly.");
    RTX_OPTION("rtx.softwareLighting", uint32_t, filterPassCount, 4,
               "How many passes of the noise filter run, from 0 to 5. Each pass doubles the reach of the one before.");
    RTX_OPTION("rtx.softwareLighting", uint32_t, maxHistoryLength, 32,
               "How many frames the traced light is averaged over. Longer is smoother, but follows changes of the light more slowly.");
    RTX_OPTION("rtx.softwareLighting", uint32_t, maxTriangles, 400000,
               "How many triangles the software scene can hold. 100000 triangles need about 11 MB of video memory. Read when the first frame is traced.");
    RTX_OPTION("rtx.softwareLighting", float, rayLength, 300.0f, "How far light is followed from one surface to the next, in meters.");
    RTX_OPTION("rtx.softwareLighting", float, maxSampleRadiance, 16.0f,
               "Brightest value a single path may add. Lower values remove bright dots, but darken the light of small, strong sources.");
    RTX_OPTION("rtx.softwareLighting", Vector3, skyZenith, Vector3(0.25f, 0.42f, 0.75f), "Radiance of the sky straight up.");
    RTX_OPTION("rtx.softwareLighting", Vector3, skyHorizon, Vector3(0.55f, 0.65f, 0.75f), "Radiance of the sky at the horizon.");
    RTX_OPTION("rtx.softwareLighting", float, relightStrength, 1.0f,
               "How far the traced light replaces the light in the picture of a D3D9 game, from 0 to 1.");
    RTX_OPTION("rtx.softwareLighting", float, relightRange, 2.0f,
               "How much brighter or darker the traced light can make a place in the picture of a D3D9 game, in powers of two.");
    RTX_OPTION("rtx.softwareLighting", float, gameSunlight, 2.0f,
               "How bright the directional lights of a D3D9 game are against the traced sky: the radiance of a white surface that faces a white light.\n"
               "Higher values make shadows of the sun darker.");
    RTX_OPTION("rtx.softwareLighting", float, groundShare, 0.3f,
               "Radiance below the horizon where a ray hits nothing, as a share of the sky at the horizon.");
  };

}
