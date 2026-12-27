#include "rtx_software_scene.h"

#include <cstring>
#include <algorithm>
#include <cmath>
#include <numeric>

namespace dxvk::softwareRt {

  namespace {
    constexpr uint32_t kBinCount = 12;

    struct BuildItem {
      Bounds bounds;
      float center[3];
    };

    // Builds a tree over boxes. A leaf turns its items into a reference with `makeLeaf(first, count)`.
    template<typename MakeLeaf>
    class TreeBuilder {
    public:
      TreeBuilder(const std::vector<BuildItem>& items, std::vector<uint32_t>& order, const uint32_t maxLeafItems,
                  std::vector<Node>& nodes, const MakeLeaf& makeLeaf)
        : m_items(items)
        , m_order(order)
        , m_maxLeafItems(maxLeafItems)
        , m_nodes(nodes)
        , m_makeLeaf(makeLeaf) { }

      // `levels` is how many levels of nodes may still follow.
      uint32_t build(const uint32_t first, const uint32_t count, const uint32_t levels) {
        if (count == 0) {
          return kEmptyRef;
        }
        if (count <= m_maxLeafItems) {
          return m_makeLeaf(first, count);
        }

        const uint32_t nodeIndex = static_cast<uint32_t>(m_nodes.size());
        m_nodes.emplace_back();

        const uint32_t leftCount = split(first, count, levels);
        const Bounds left = getBounds(first, leftCount);
        const Bounds right = getBounds(first + leftCount, count - leftCount);
        const uint32_t child0 = build(first, leftCount, levels - 1);
        const uint32_t child1 = build(first + leftCount, count - leftCount, levels - 1);

        Node& node = m_nodes[nodeIndex];
        std::copy_n(left.min, 3, node.min0);
        std::copy_n(left.max, 3, node.max0);
        std::copy_n(right.min, 3, node.min1);
        std::copy_n(right.max, 3, node.max1);
        node.child0 = child0;
        node.child1 = child1;
        node.padding0 = 0;
        node.padding1 = 0;
        return nodeIndex;
      }

    private:
      Bounds getBounds(const uint32_t first, const uint32_t count) const {
        Bounds result;
        for (uint32_t i = first; i < first + count; i++) {
          result.grow(m_items[m_order[i]].bounds);
        }
        return result;
      }

      // Whether halving from here on still fits `count` items into the levels that remain.
      bool fitsWhenHalved(const uint32_t count, const uint32_t levels) const {
        return levels >= 32 || (uint64_t(m_maxLeafItems) << levels) >= count;
      }

      uint32_t splitInHalf(const uint32_t first, const uint32_t count, const uint32_t axis) {
        const auto begin = m_order.begin() + first;
        std::nth_element(begin, begin + count / 2, begin + count, [&](const uint32_t a, const uint32_t b) {
          return m_items[a].center[axis] < m_items[b].center[axis];
        });
        return count / 2;
      }

      // Orders the items into two groups by the surface area heuristic, and returns the size of the first.
      uint32_t split(const uint32_t first, const uint32_t count, const uint32_t levels) {
        float low[3] = { 1e30f, 1e30f, 1e30f };
        float high[3] = { -1e30f, -1e30f, -1e30f };
        for (uint32_t i = first; i < first + count; i++) {
          for (uint32_t axis = 0; axis < 3; axis++) {
            low[axis] = std::min(low[axis], m_items[m_order[i]].center[axis]);
            high[axis] = std::max(high[axis], m_items[m_order[i]].center[axis]);
          }
        }

        uint32_t widestAxis = 0;
        for (uint32_t axis = 1; axis < 3; axis++) {
          if (high[axis] - low[axis] > high[widestAxis] - low[widestAxis]) {
            widestAxis = axis;
          }
        }

        float bestCost = 1e30f;
        uint32_t bestAxis = 3;
        uint32_t bestBin = 0;
        for (uint32_t axis = 0; axis < 3; axis++) {
          if (!(high[axis] - low[axis] > 1e-5f)) {
            continue;
          }
          Bounds binBounds[kBinCount];
          uint32_t binItems[kBinCount] = {};
          for (uint32_t i = first; i < first + count; i++) {
            const BuildItem& item = m_items[m_order[i]];
            const uint32_t bin = getBin(item.center[axis], low[axis], high[axis]);
            binBounds[bin].grow(item.bounds);
            binItems[bin]++;
          }

          float rightCost[kBinCount] = {};
          Bounds sweep;
          uint32_t sweepItems = 0;
          for (uint32_t bin = kBinCount - 1; bin > 0; bin--) {
            sweep.grow(binBounds[bin]);
            sweepItems += binItems[bin];
            rightCost[bin] = sweep.halfArea() * static_cast<float>(sweepItems);
          }
          sweep = Bounds();
          sweepItems = 0;
          for (uint32_t bin = 1; bin < kBinCount; bin++) {
            sweep.grow(binBounds[bin - 1]);
            sweepItems += binItems[bin - 1];
            const float cost = sweep.halfArea() * static_cast<float>(sweepItems) + rightCost[bin];
            if (sweepItems > 0 && sweepItems < count && cost < bestCost) {
              bestCost = cost;
              bestAxis = axis;
              bestBin = bin;
            }
          }
        }

        if (bestAxis == 3) {
          return splitInHalf(first, count, widestAxis);
        }

        const auto begin = m_order.begin() + first;
        const auto middle = std::partition(begin, begin + count, [&](const uint32_t index) {
          return getBin(m_items[index].center[bestAxis], low[bestAxis], high[bestAxis]) < bestBin;
        });
        const uint32_t leftCount = static_cast<uint32_t>(middle - begin);
        // An uneven split must leave enough levels for the larger side.
        if (!fitsWhenHalved(std::max(leftCount, count - leftCount), levels - 1)) {
          return splitInHalf(first, count, widestAxis);
        }
        return leftCount;
      }

      static uint32_t getBin(const float center, const float low, const float high) {
        const float scaled = (center - low) * (kBinCount / (high - low));
        return std::min(static_cast<uint32_t>(std::max(scaled, 0.0f)), kBinCount - 1);
      }

      const std::vector<BuildItem>& m_items;
      std::vector<uint32_t>& m_order;
      const uint32_t m_maxLeafItems;
      std::vector<Node>& m_nodes;
      const MakeLeaf& m_makeLeaf;
    };

    template<typename MakeLeaf>
    uint32_t buildTree(const std::vector<BuildItem>& items, std::vector<uint32_t>& order, const uint32_t maxLeafItems,
                       const uint32_t maxDepth, std::vector<Node>& nodes, const MakeLeaf& makeLeaf) {
      order.resize(items.size());
      std::iota(order.begin(), order.end(), 0u);
      TreeBuilder<MakeLeaf> builder(items, order, maxLeafItems, nodes, makeLeaf);
      return builder.build(0, static_cast<uint32_t>(items.size()), maxDepth);
    }

    bool hasArea(const Triangle& triangle) {
      const float* a = triangle.edge1;
      const float* b = triangle.edge2;
      const float x = a[1] * b[2] - a[2] * b[1];
      const float y = a[2] * b[0] - a[0] * b[2];
      const float z = a[0] * b[1] - a[1] * b[0];
      const float squared = x * x + y * y + z * z;
      return squared > 1e-20f && std::isfinite(squared)
          && std::isfinite(triangle.corner[0] + triangle.corner[1] + triangle.corner[2]);
    }

    uint32_t relocate(const uint32_t reference, const uint32_t firstNode, const uint32_t firstTriangle) {
      if (reference == kEmptyRef) {
        return reference;
      }
      return (reference & kLeafBit) ? reference + (firstTriangle << 3) : reference + firstNode;
    }
  }

  void Bounds::grow(const float* point) {
    for (uint32_t axis = 0; axis < 3; axis++) {
      min[axis] = std::min(min[axis], point[axis]);
      max[axis] = std::max(max[axis], point[axis]);
    }
  }

  void Bounds::grow(const Bounds& other) {
    for (uint32_t axis = 0; axis < 3; axis++) {
      min[axis] = std::min(min[axis], other.min[axis]);
      max[axis] = std::max(max[axis], other.max[axis]);
    }
  }

  float Bounds::halfArea() const {
    if (isEmpty()) {
      return 0.0f;
    }
    const float x = max[0] - min[0];
    const float y = max[1] - min[1];
    const float z = max[2] - min[2];
    return x * y + y * z + z * x;
  }

  Mesh buildMesh(const std::vector<Triangle>& triangles, const std::vector<TriangleTexcoords>& texcoords) {
    std::vector<BuildItem> items;
    std::vector<uint32_t> sources;
    items.reserve(triangles.size());
    sources.reserve(triangles.size());
    Mesh mesh;
    for (uint32_t i = 0; i < triangles.size(); i++) {
      const Triangle& triangle = triangles[i];
      if (!hasArea(triangle)) {
        continue;
      }
      BuildItem item;
      item.bounds.grow(triangle.corner);
      for (const float* edge : { triangle.edge1, triangle.edge2 }) {
        const float point[3] = { triangle.corner[0] + edge[0], triangle.corner[1] + edge[1], triangle.corner[2] + edge[2] };
        item.bounds.grow(point);
      }
      for (uint32_t axis = 0; axis < 3; axis++) {
        item.center[axis] = 0.5f * (item.bounds.min[axis] + item.bounds.max[axis]);
      }
      mesh.bounds.grow(item.bounds);
      items.push_back(item);
      sources.push_back(i);
    }

    std::vector<uint32_t> order;
    mesh.root = buildTree(items, order, kMaxLeafTriangles, kMaxMeshDepth, mesh.nodes, [](const uint32_t first, const uint32_t count) {
      return kLeafBit | (first << 3) | count;
    });
    mesh.triangles.reserve(order.size());
    for (const uint32_t index : order) {
      mesh.triangles.push_back(triangles[sources[index]]);
    }
    if (texcoords.size() == triangles.size()) {
      mesh.texcoords.reserve(order.size());
      for (const uint32_t index : order) {
        mesh.texcoords.push_back(texcoords[sources[index]]);
      }
    }
    return mesh;
  }

  std::vector<Triangle> readTriangles(const DrawSource& source) {
    std::vector<Triangle> triangles;
    if (source.positions == nullptr || source.stride < sizeof(float) * 3) {
      return triangles;
    }
    const size_t readableVertices = source.positionSize < sizeof(float) * 3 ? 0
      : (source.positionSize - sizeof(float) * 3) / source.stride + 1;
    const size_t vertexCount = std::min<size_t>(source.vertexCount, readableVertices);
    const size_t indexStride = source.hasWideIndices ? sizeof(uint32_t) : sizeof(uint16_t);
    const size_t cornerCount = source.indices == nullptr ? vertexCount
      : std::min<size_t>(source.indexCount, source.indexSize / indexStride);
    if (cornerCount < 3) {
      return triangles;
    }

    const auto readCorner = [&](const size_t corner, float (&position)[3]) {
      size_t vertex = corner;
      if (source.indices != nullptr) {
        const uint8_t* index = static_cast<const uint8_t*>(source.indices) + corner * indexStride;
        uint32_t wide = 0;
        uint16_t narrow = 0;
        if (source.hasWideIndices) {
          std::memcpy(&wide, index, sizeof(wide));
        } else {
          std::memcpy(&narrow, index, sizeof(narrow));
        }
        vertex = source.hasWideIndices ? wide : narrow;
      }
      if (vertex >= vertexCount) {
        return false;
      }
      std::memcpy(position, static_cast<const uint8_t*>(source.positions) + vertex * source.stride, sizeof(position));
      return std::isfinite(position[0]) && std::isfinite(position[1]) && std::isfinite(position[2]);
    };

    const bool isList = source.topology == DrawSource::Topology::List;
    const size_t triangleCount = isList ? cornerCount / 3 : cornerCount - 2;
    triangles.reserve(triangleCount);
    for (size_t i = 0; i < triangleCount; i++) {
      const size_t first = isList ? i * 3 : source.topology == DrawSource::Topology::Fan ? 0 : i;
      const size_t second = isList ? first + 1 : i + 1;
      float corners[3][3];
      if (!readCorner(first, corners[0]) || !readCorner(second, corners[1]) || !readCorner(second + 1, corners[2])) {
        continue;
      }
      Triangle triangle = {};
      triangle.albedo = 0xffffff;
      for (uint32_t k = 0; k < 3; k++) {
        triangle.corner[k] = corners[0][k];
        triangle.edge1[k] = corners[1][k] - corners[0][k];
        triangle.edge2[k] = corners[2][k] - corners[0][k];
      }
      triangles.push_back(triangle);
    }
    return triangles;
  }

  bool invert(const Transform& transform, Transform& result) {
    const auto& m = transform.rows;
    const double c00 = double(m[1][1]) * m[2][2] - double(m[1][2]) * m[2][1];
    const double c10 = double(m[1][2]) * m[2][0] - double(m[1][0]) * m[2][2];
    const double c20 = double(m[1][0]) * m[2][1] - double(m[1][1]) * m[2][0];
    const double determinant = m[0][0] * c00 + m[0][1] * c10 + m[0][2] * c20;
    if (!(std::abs(determinant) > 1e-30) || !std::isfinite(determinant)) {
      return false;
    }
    const double inverse[3][3] = {
      { c00, double(m[0][2]) * m[2][1] - double(m[0][1]) * m[2][2], double(m[0][1]) * m[1][2] - double(m[0][2]) * m[1][1] },
      { c10, double(m[0][0]) * m[2][2] - double(m[0][2]) * m[2][0], double(m[0][2]) * m[1][0] - double(m[0][0]) * m[1][2] },
      { c20, double(m[0][1]) * m[2][0] - double(m[0][0]) * m[2][1], double(m[0][0]) * m[1][1] - double(m[0][1]) * m[1][0] },
    };
    for (uint32_t row = 0; row < 3; row++) {
      double translation = 0.0;
      for (uint32_t column = 0; column < 3; column++) {
        const double value = inverse[row][column] / determinant;
        result.rows[row][column] = static_cast<float>(value);
        translation -= value * m[column][3];
      }
      result.rows[row][3] = static_cast<float>(translation);
    }
    return true;
  }

  Bounds transformBounds(const Transform& transform, const Bounds& bounds) {
    Bounds result;
    if (bounds.isEmpty()) {
      return result;
    }
    for (uint32_t row = 0; row < 3; row++) {
      float low = transform.rows[row][3];
      float high = low;
      for (uint32_t axis = 0; axis < 3; axis++) {
        const float a = transform.rows[row][axis] * bounds.min[axis];
        const float b = transform.rows[row][axis] * bounds.max[axis];
        low += std::min(a, b);
        high += std::max(a, b);
      }
      result.min[row] = low;
      result.max[row] = high;
    }
    return result;
  }

  RangeAllocator::RangeAllocator(const uint32_t capacity) {
    m_free.push_back({ 0, capacity });
  }

  uint32_t RangeAllocator::allocate(const uint32_t count) {
    for (auto range = m_free.begin(); range != m_free.end(); ++range) {
      if (range->count < count) {
        continue;
      }
      const uint32_t first = range->first;
      range->first += count;
      range->count -= count;
      if (range->count == 0) {
        m_free.erase(range);
      }
      return first;
    }
    return kNoSpace;
  }

  void RangeAllocator::free(const uint32_t first, const uint32_t count) {
    if (count == 0) {
      return;
    }
    auto next = std::lower_bound(m_free.begin(), m_free.end(), first, [](const Range& range, const uint32_t position) {
      return range.first < position;
    });
    next = m_free.insert(next, { first, count });
    if (next + 1 != m_free.end() && next->first + next->count == (next + 1)->first) {
      next->count += (next + 1)->count;
      m_free.erase(next + 1);
    }
    if (next != m_free.begin() && (next - 1)->first + (next - 1)->count == next->first) {
      (next - 1)->count += next->count;
      m_free.erase(next);
    }
  }

  Scene::Scene(const uint32_t maxTriangles, const uint32_t maxNodes)
    : m_nodes(size_t(kMaxInstances) + maxNodes)
    , m_triangles(maxTriangles)
    , m_texcoords(maxTriangles)
    , m_nodeSpace(maxNodes)
    , m_triangleSpace(maxTriangles) { }

  bool Scene::setMesh(const MeshId id, Mesh&& mesh) {
    removeMesh(id);
    if (mesh.triangles.empty()) {
      return true;
    }

    PlacedMesh placed;
    placed.triangleCount = static_cast<uint32_t>(mesh.triangles.size());
    placed.nodeCount = static_cast<uint32_t>(mesh.nodes.size());
    placed.bounds = mesh.bounds;
    placed.firstTriangle = m_triangleSpace.allocate(placed.triangleCount);
    if (placed.firstTriangle == RangeAllocator::kNoSpace) {
      return false;
    }
    placed.firstNode = kMaxInstances;
    if (placed.nodeCount > 0) {
      const uint32_t firstNode = m_nodeSpace.allocate(placed.nodeCount);
      if (firstNode == RangeAllocator::kNoSpace) {
        m_triangleSpace.free(placed.firstTriangle, placed.triangleCount);
        return false;
      }
      placed.firstNode += firstNode;
    }

    for (Node& node : mesh.nodes) {
      node.child0 = relocate(node.child0, placed.firstNode, placed.firstTriangle);
      node.child1 = relocate(node.child1, placed.firstNode, placed.firstTriangle);
    }
    placed.root = relocate(mesh.root, placed.firstNode, placed.firstTriangle);
    std::copy(mesh.nodes.begin(), mesh.nodes.end(), m_nodes.begin() + placed.firstNode);
    std::copy(mesh.triangles.begin(), mesh.triangles.end(), m_triangles.begin() + placed.firstTriangle);
    mesh.texcoords.resize(mesh.triangles.size());
    std::copy(mesh.texcoords.begin(), mesh.texcoords.end(), m_texcoords.begin() + placed.firstTriangle);

    m_changes.triangles.push_back({ placed.firstTriangle, placed.triangleCount, id });
    if (placed.nodeCount > 0) {
      m_changes.nodes.push_back({ placed.firstNode, placed.nodeCount, id });
    }
    m_triangleCount += placed.triangleCount;
    m_meshes.emplace(id, placed);
    m_changes.isTopChanged = true;
    return true;
  }

  void Scene::removeMesh(const MeshId id) {
    const auto found = m_meshes.find(id);
    if (found == m_meshes.end()) {
      return;
    }
    const PlacedMesh& placed = found->second;
    m_triangleSpace.free(placed.firstTriangle, placed.triangleCount);
    m_nodeSpace.free(placed.firstNode - kMaxInstances, placed.nodeCount);
    m_triangleCount -= placed.triangleCount;
    m_meshes.erase(found);

    const auto isOfMesh = [id](const Upload& upload) { return upload.mesh == id; };
    m_changes.triangles.erase(std::remove_if(m_changes.triangles.begin(), m_changes.triangles.end(), isOfMesh), m_changes.triangles.end());
    m_changes.nodes.erase(std::remove_if(m_changes.nodes.begin(), m_changes.nodes.end(), isOfMesh), m_changes.nodes.end());
    m_changes.isTopChanged = true;
  }

  void Scene::setInstance(const InstanceId id, const MeshId mesh, const Transform& transform, const uint32_t material) {
    m_instances[id] = { mesh, transform, material };
    m_changes.isTopChanged = true;
  }

  void Scene::removeInstance(const InstanceId id) {
    if (m_instances.erase(id) > 0) {
      m_changes.isTopChanged = true;
    }
  }

  void Scene::addFrameInstance(const MeshId mesh, const Transform& transform, const uint32_t material) {
    m_frameInstances.push_back({ mesh, transform, material });
  }

  void Scene::endFrame() {
    m_frameInstances.clear();
  }

  Scene::Changes Scene::update() {
    if (m_changes.isTopChanged || m_hadFrameInstances || !m_frameInstances.empty()) {
      m_changes.isTopChanged = true;
      buildTop();
    }
    m_hadFrameInstances = !m_frameInstances.empty();

    Changes changes = std::move(m_changes);
    m_changes = Changes();
    return changes;
  }

  void Scene::buildTop() {
    std::vector<BuildItem> items;
    std::vector<Instance> instances;
    items.reserve(m_instances.size() + m_frameInstances.size());
    instances.reserve(items.capacity());

    const auto add = [&](const PlacedInstance& source) {
      const auto mesh = m_meshes.find(source.mesh);
      if (mesh == m_meshes.end() || instances.size() >= kMaxInstances) {
        return;
      }
      Instance instance = {};
      if (!invert(source.transform, instance.worldToObject)) {
        return;
      }
      instance.objectToWorld = source.transform;
      instance.root = mesh->second.root;
      instance.material = source.material;
      BuildItem item;
      item.bounds = transformBounds(source.transform, mesh->second.bounds);
      for (uint32_t axis = 0; axis < 3; axis++) {
        item.center[axis] = 0.5f * (item.bounds.min[axis] + item.bounds.max[axis]);
      }
      items.push_back(item);
      instances.push_back(instance);
    };
    for (const auto& [id, instance] : m_instances) {
      add(instance);
    }
    for (const PlacedInstance& instance : m_frameInstances) {
      add(instance);
    }

    std::vector<Node> nodes;
    std::vector<uint32_t> order;
    m_root = buildTree(items, order, 1, kMaxTopDepth, nodes, [&](const uint32_t first, const uint32_t) {
      return kLeafBit | order[first];
    });
    std::copy(nodes.begin(), nodes.end(), m_nodes.begin());
    m_gpuInstances = std::move(instances);
    m_changes.topNodeCount = static_cast<uint32_t>(nodes.size());
    m_changes.instanceCount = static_cast<uint32_t>(m_gpuInstances.size());
  }

}
