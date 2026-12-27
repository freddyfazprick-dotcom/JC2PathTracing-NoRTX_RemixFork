#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

// The scene that software rays are traced against on GPUs without ray tracing hardware.
// Nothing here depends on DXVK, Vulkan or Windows, so that tests/software_scene_test.cpp can check it anywhere.
namespace dxvk::softwareRt {

  // References to children of a node, as rtx/pass/software_lighting/software_lighting.slangh reads them:
  //   kEmptyRef                      nothing
  //   kLeafBit | first << 3 | count  triangles of a mesh, at most kMaxLeafTriangles
  //   kLeafBit | index               an instance, in the tree over the instances
  //   anything else                  the index of another node
  constexpr uint32_t kLeafBit = 0x80000000u;
  constexpr uint32_t kEmptyRef = 0xffffffffu;
  constexpr uint32_t kMaxLeafTriangles = 4;

  // The walk keeps at most one reference per level, so these limits size the stack in the shader.
  constexpr uint32_t kMaxMeshDepth = 24;
  constexpr uint32_t kMaxTopDepth = 16;

  constexpr uint32_t kMaxInstances = 16384;

  struct Bounds {
    float min[3] = { 1e30f, 1e30f, 1e30f };
    float max[3] = { -1e30f, -1e30f, -1e30f };

    void grow(const float* point);
    void grow(const Bounds& other);
    float halfArea() const;
    bool isEmpty() const { return min[0] > max[0]; }
  };

  // The boxes of both children are stored in the parent, so one fetch decides about both.
  struct Node {
    float min0[3];
    uint32_t child0;
    float max0[3];
    uint32_t child1;
    float min1[3];
    uint32_t padding0;
    float max1[3];
    uint32_t padding1;
  };
  static_assert(sizeof(Node) == 64);

  // Colors are R8G8B8 with red in the lowest byte.
  struct Triangle {
    float corner[3];
    uint32_t albedo;
    float edge1[3];
    uint32_t emissive;
    float edge2[3];
    float emissiveIntensity;
  };
  static_assert(sizeof(Triangle) == 48);

  // Texture coordinates of the three corners, each packed as two halves. Kept apart from the triangles, because only the
  // closest hit needs them.
  struct TriangleTexcoords {
    uint32_t corners[3] = {};
  };
  static_assert(sizeof(TriangleTexcoords) == 12);

  struct Transform {
    // Three rows of an affine matrix, applied to column vectors.
    float rows[3][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } };
  };

  struct Instance {
    Transform worldToObject;
    Transform objectToWorld;
    uint32_t root;
    // An index into the materials of the frame, which the scene only passes on.
    uint32_t material;
    uint32_t padding[2];
  };
  static_assert(sizeof(Instance) == 112);

  // A mesh with its tree. References are relative to the mesh until the scene gives it a place.
  struct Mesh {
    std::vector<Node> nodes;
    std::vector<Triangle> triangles;
    // Empty for a mesh without texture coordinates, otherwise one entry per triangle.
    std::vector<TriangleTexcoords> texcoords;
    Bounds bounds;
    uint32_t root = kEmptyRef;
  };

  // Builds the tree and orders the triangles by its leaves. Triangles without an area are dropped.
  // `texcoords` is empty or has one entry per triangle.
  Mesh buildMesh(const std::vector<Triangle>& triangles, const std::vector<TriangleTexcoords>& texcoords = {});

  // Vertices and indices as a game draws them.
  struct DrawSource {
    enum class Topology : uint8_t { List, Strip, Fan };

    const void* positions = nullptr;
    // Counts from `positions`, which point at three floats of the first vertex.
    size_t positionSize = 0;
    uint32_t stride = 0;
    uint32_t vertexCount = 0;
    // Without indices, the vertices are used in their order.
    const void* indices = nullptr;
    size_t indexSize = 0;
    uint32_t indexCount = 0;
    bool hasWideIndices = false;
    Topology topology = Topology::List;
  };

  // White triangles of a draw. Those with an index or a position outside of the buffers are left out.
  std::vector<Triangle> readTriangles(const DrawSource& source);

  // Returns false when the matrix cannot be inverted.
  bool invert(const Transform& transform, Transform& result);
  Bounds transformBounds(const Transform& transform, const Bounds& bounds);

  // First fit allocator over a fixed number of elements.
  class RangeAllocator {
  public:
    static constexpr uint32_t kNoSpace = 0xffffffffu;

    explicit RangeAllocator(uint32_t capacity);

    uint32_t allocate(uint32_t count);
    void free(uint32_t first, uint32_t count);

  private:
    struct Range {
      uint32_t first;
      uint32_t count;
    };
    // Sorted by position, and neighboring free ranges are always merged.
    std::vector<Range> m_free;
  };

  using MeshId = uint64_t;
  using InstanceId = uint64_t;

  // Meshes and instances, and the changes the GPU copies of them still need.
  // The first kMaxInstances nodes belong to the tree over the instances.
  class Scene {
  public:
    struct Upload {
      uint32_t first;
      uint32_t count;
      // Data of a mesh that was removed before its upload is dropped with it.
      MeshId mesh;
    };

    struct Changes {
      // The texture coordinates change together with the triangles.
      std::vector<Upload> triangles;
      std::vector<Upload> nodes;
      uint32_t topNodeCount = 0;
      uint32_t instanceCount = 0;
      bool isTopChanged = false;
    };

    Scene(uint32_t maxTriangles, uint32_t maxNodes);

    // Returns false when there is no space left. An existing mesh with this id is replaced.
    bool setMesh(MeshId id, Mesh&& mesh);
    void removeMesh(MeshId id);

    // Retained instances stay until they are removed. Setting one again updates it.
    void setInstance(InstanceId id, MeshId mesh, const Transform& transform, uint32_t material);
    void removeInstance(InstanceId id);
    // Frame instances are gone after endFrame.
    void addFrameInstance(MeshId mesh, const Transform& transform, uint32_t material);
    void endFrame();

    // Rebuilds the tree over the instances if needed, and hands over what changed since the last call.
    Changes update();

    uint32_t getRoot() const { return m_root; }
    uint32_t getMeshCount() const { return static_cast<uint32_t>(m_meshes.size()); }
    uint32_t getTriangleCount() const { return m_triangleCount; }
    uint32_t getInstanceCount() const { return static_cast<uint32_t>(m_gpuInstances.size()); }

    const std::vector<Node>& getNodes() const { return m_nodes; }
    const std::vector<Triangle>& getTriangles() const { return m_triangles; }
    const std::vector<TriangleTexcoords>& getTexcoords() const { return m_texcoords; }
    const std::vector<Instance>& getInstances() const { return m_gpuInstances; }

  private:
    struct PlacedMesh {
      uint32_t firstTriangle;
      uint32_t triangleCount;
      uint32_t firstNode;
      uint32_t nodeCount;
      uint32_t root;
      Bounds bounds;
    };

    struct PlacedInstance {
      MeshId mesh;
      Transform transform;
      uint32_t material;
    };

    void buildTop();

    std::vector<Node> m_nodes;
    std::vector<Triangle> m_triangles;
    std::vector<TriangleTexcoords> m_texcoords;
    RangeAllocator m_nodeSpace;
    RangeAllocator m_triangleSpace;

    std::unordered_map<MeshId, PlacedMesh> m_meshes;
    std::unordered_map<InstanceId, PlacedInstance> m_instances;
    std::vector<PlacedInstance> m_frameInstances;
    std::vector<Instance> m_gpuInstances;

    Changes m_changes;
    uint32_t m_root = kEmptyRef;
    uint32_t m_triangleCount = 0;
    bool m_hadFrameInstances = false;
  };

}
