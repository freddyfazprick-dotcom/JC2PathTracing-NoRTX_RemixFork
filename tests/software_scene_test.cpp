#include "rtx_software_capture.h"
#include "rtx_software_scene.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>

using namespace dxvk::softwareRt;

namespace {
  int s_failures = 0;

  void check(const bool condition, const char* text) {
    if (!condition) {
      std::printf("FAILED: %s\n", text);
      s_failures++;
    }
  }

  struct Ray {
    float origin[3];
    float direction[3];
  };

  bool intersect(const Triangle& t, const float* o, const float* d, float& distance) {
    const float* e = t.edge1;
    const float* f = t.edge2;
    const float p[3] = { d[1] * f[2] - d[2] * f[1], d[2] * f[0] - d[0] * f[2], d[0] * f[1] - d[1] * f[0] };
    const float determinant = e[0] * p[0] + e[1] * p[1] + e[2] * p[2];
    if (determinant == 0.0f) {
      return false;
    }
    const float s[3] = { o[0] - t.corner[0], o[1] - t.corner[1], o[2] - t.corner[2] };
    const float u = (s[0] * p[0] + s[1] * p[1] + s[2] * p[2]) / determinant;
    const float q[3] = { s[1] * e[2] - s[2] * e[1], s[2] * e[0] - s[0] * e[2], s[0] * e[1] - s[1] * e[0] };
    const float v = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) / determinant;
    const float r = (f[0] * q[0] + f[1] * q[1] + f[2] * q[2]) / determinant;
    if (u < 0.0f || v < 0.0f || u + v > 1.0f || r <= 0.0f || r >= distance) {
      return false;
    }
    distance = r;
    return true;
  }

  Ray toObject(const Instance& instance, const Ray& ray) {
    Ray result;
    for (int row = 0; row < 3; row++) {
      const float* m = instance.worldToObject.rows[row];
      result.origin[row] = m[0] * ray.origin[0] + m[1] * ray.origin[1] + m[2] * ray.origin[2] + m[3];
      result.direction[row] = m[0] * ray.direction[0] + m[1] * ray.direction[1] + m[2] * ray.direction[2];
    }
    return result;
  }

  bool intersectBox(const float* low, const float* high, const Ray& ray, const float maxDistance) {
    float entry = 0.0f;
    float exit = maxDistance;
    for (int axis = 0; axis < 3; axis++) {
      const float inverse = 1.0f / (std::abs(ray.direction[axis]) > 1e-20f ? ray.direction[axis] : 1e-20f);
      const float a = (low[axis] - ray.origin[axis]) * inverse;
      const float b = (high[axis] - ray.origin[axis]) * inverse;
      entry = std::max(entry, std::min(a, b));
      exit = std::min(exit, std::max(a, b));
    }
    return entry <= exit * 1.0000004f;
  }

  struct Walk {
    const Scene& scene;
    uint32_t deepest = 0;
    uint32_t visited = 0;

    void walk(const uint32_t reference, const Ray& world, const Ray& local, const bool isInMesh, const uint32_t depth, float& distance) {
      if (reference == kEmptyRef) {
        return;
      }
      deepest = std::max(deepest, depth);
      visited++;
      if (reference & kLeafBit) {
        const uint32_t value = reference & ~kLeafBit;
        if (!isInMesh) {
          const Instance& instance = scene.getInstances()[value];
          walk(instance.root, world, toObject(instance, world), true, depth, distance);
          return;
        }
        for (uint32_t i = value >> 3; i < (value >> 3) + (value & 7); i++) {
          intersect(scene.getTriangles()[i], local.origin, local.direction, distance);
        }
        return;
      }
      const Node& node = scene.getNodes()[reference];
      if (node.child0 != kEmptyRef && intersectBox(node.min0, node.max0, local, distance)) {
        walk(node.child0, world, local, isInMesh, depth + 1, distance);
      }
      if (node.child1 != kEmptyRef && intersectBox(node.min1, node.max1, local, distance)) {
        walk(node.child1, world, local, isInMesh, depth + 1, distance);
      }
    }
  };

  std::vector<Triangle> makeTriangles(std::mt19937& random, const uint32_t count, const float size) {
    std::uniform_real_distribution<float> place(-10.0f, 10.0f);
    std::uniform_real_distribution<float> edge(-size, size);
    std::vector<Triangle> result(count);
    for (Triangle& triangle : result) {
      triangle = {};
      for (int axis = 0; axis < 3; axis++) {
        triangle.corner[axis] = place(random);
        triangle.edge1[axis] = edge(random);
        triangle.edge2[axis] = edge(random);
      }
    }
    return result;
  }

  Transform makeTransform(std::mt19937& random) {
    std::uniform_real_distribution<float> angle(0.0f, 6.28f);
    std::uniform_real_distribution<float> place(-40.0f, 40.0f);
    std::uniform_real_distribution<float> scale(0.5f, 2.0f);
    const float a = angle(random);
    const float s = scale(random);
    Transform result;
    const float rows[3][4] = {
      { std::cos(a) * s, 0.0f, std::sin(a) * s, place(random) },
      { 0.0f, scale(random), 0.0f, place(random) },
      { -std::sin(a) * s, 0.0f, std::cos(a) * s, place(random) },
    };
    std::copy(&rows[0][0], &rows[0][0] + 12, &result.rows[0][0]);
    return result;
  }

  void compareWithBruteForce(const Scene& scene, std::mt19937& random, const char* text) {
    std::uniform_real_distribution<float> place(-60.0f, 60.0f);
    std::normal_distribution<float> aim;
    uint32_t hits = 0;
    uint32_t different = 0;
    Walk walk { scene };
    for (int i = 0; i < 2000; i++) {
      Ray ray;
      for (int axis = 0; axis < 3; axis++) {
        ray.origin[axis] = place(random);
        ray.direction[axis] = aim(random);
      }
      float expected = 1000.0f;
      for (const Instance& instance : scene.getInstances()) {
        // All triangles that the tree of the instance leads to.
        const Ray local = toObject(instance, ray);
        std::vector<uint32_t> open = { instance.root };
        while (!open.empty()) {
          const uint32_t reference = open.back();
          open.pop_back();
          if (reference == kEmptyRef) {
            continue;
          }
          if (reference & kLeafBit) {
            const uint32_t value = reference & ~kLeafBit;
            for (uint32_t t = value >> 3; t < (value >> 3) + (value & 7); t++) {
              intersect(scene.getTriangles()[t], local.origin, local.direction, expected);
            }
            continue;
          }
          open.push_back(scene.getNodes()[reference].child0);
          open.push_back(scene.getNodes()[reference].child1);
        }
      }
      float found = 1000.0f;
      walk.walk(scene.getRoot(), ray, ray, false, 0, found);
      hits += expected < 1000.0f;
      different += found != expected;
    }
    std::printf("%s: %u of 2000 rays hit, %u differ, depth %u, %.0f steps per ray\n", text, hits, different, walk.deepest, walk.visited / 2000.0);
    check(hits > 30, "enough rays hit something");
    check(different == 0, "the walk finds what brute force finds");
    check(walk.deepest <= kMaxMeshDepth + kMaxTopDepth, "the walk fits the stack of the shader");
  }

  uint32_t countTriangles(const Mesh& mesh, const uint32_t reference, const uint32_t depth, uint32_t& deepest) {
    if (reference == kEmptyRef) {
      return 0;
    }
    deepest = std::max(deepest, depth);
    if (reference & kLeafBit) {
      return reference & 7;
    }
    return countTriangles(mesh, mesh.nodes[reference].child0, depth + 1, deepest)
         + countTriangles(mesh, mesh.nodes[reference].child1, depth + 1, deepest);
  }

  void testMesh() {
    std::mt19937 random(1);
    std::vector<Triangle> triangles = makeTriangles(random, 5000, 0.5f);
    triangles[7].edge2[0] = triangles[7].edge2[1] = triangles[7].edge2[2] = 0.0f;
    triangles[8].corner[0] = std::nanf("");
    const Mesh mesh = buildMesh(triangles);
    uint32_t deepest = 0;
    check(mesh.triangles.size() == 4998, "triangles without an area are dropped");
    check(countTriangles(mesh, mesh.root, 0, deepest) == 4998, "every triangle is in one leaf");

    // Triangles whose sizes and places grow exponentially make very uneven trees.
    std::vector<Triangle> uneven;
    for (int i = 0; i < 60000; i++) {
      Triangle triangle = {};
      const float place = std::pow(1.0002f, static_cast<float>(i));
      triangle.corner[0] = place;
      triangle.edge1[1] = place * 0.001f + 0.001f;
      triangle.edge2[2] = place * 0.001f + 0.001f;
      if (std::isfinite(place) && place < 1e6f) {
        uneven.push_back(triangle);
      }
    }
    const Mesh unevenMesh = buildMesh(uneven);
    deepest = 0;
    check(countTriangles(unevenMesh, unevenMesh.root, 0, deepest) == uneven.size(), "an uneven mesh is complete");
    check(deepest <= kMaxMeshDepth, "an uneven mesh stays within the depth limit");

    // Triangles that all lie in the same spot cannot be separated.
    const std::vector<Triangle> same(3000, uneven[0]);
    const Mesh sameMesh = buildMesh(same);
    deepest = 0;
    check(countTriangles(sameMesh, sameMesh.root, 0, deepest) == 3000 && deepest <= kMaxMeshDepth, "equal triangles are handled");

    check(buildMesh({}).root == kEmptyRef, "an empty mesh has no root");
  }

  // Every triangle carries its own number as a texture coordinate, so a mix-up while the tree orders them shows.
  void testTexcoords() {
    std::mt19937 random(9);
    std::vector<Triangle> triangles = makeTriangles(random, 1000, 1.0f);
    std::vector<TriangleTexcoords> texcoords(triangles.size());
    for (uint32_t i = 0; i < triangles.size(); i++) {
      triangles[i].albedo = i;
      texcoords[i].corners[0] = i;
      texcoords[i].corners[2] = i * 3;
    }
    triangles[5].corner[1] = std::nanf("");
    Scene scene(3000, 3000);
    check(scene.setMesh(1, buildMesh(makeTriangles(random, 100, 1.0f))), "a mesh without texture coordinates fits");
    check(scene.setMesh(2, buildMesh(triangles, texcoords)), "a mesh with texture coordinates fits");
    scene.setInstance(1, 2, Transform(), 42);
    const Scene::Changes changes = scene.update();
    bool isMatching = true;
    for (const Scene::Upload& upload : changes.triangles) {
      for (uint32_t i = upload.first; i < upload.first + upload.count; i++) {
        const uint32_t expected = upload.mesh == 2 ? scene.getTriangles()[i].albedo : 0;
        isMatching &= scene.getTexcoords()[i].corners[0] == expected && scene.getTexcoords()[i].corners[2] == expected * 3;
      }
    }
    check(isMatching, "texture coordinates stay with their triangles");
    check(scene.getInstances()[0].material == 42, "an instance keeps its material");
  }

  void testAllocator() {
    RangeAllocator space(100);
    const uint32_t a = space.allocate(40);
    const uint32_t b = space.allocate(40);
    const uint32_t c = space.allocate(20);
    check(a == 0 && b == 40 && c == 80, "ranges follow each other");
    check(space.allocate(1) == RangeAllocator::kNoSpace, "a full space refuses");
    space.free(a, 40);
    space.free(c, 20);
    check(space.allocate(50) == RangeAllocator::kNoSpace, "separate free ranges are not joined");
    space.free(b, 40);
    check(space.allocate(100) == 0, "neighbors are merged again");
  }

  void testTransforms() {
    std::mt19937 random(5);
    for (int i = 0; i < 100; i++) {
      const Transform transform = makeTransform(random);
      Transform inverse;
      check(invert(transform, inverse), "a usual matrix has an inverse");
      for (int row = 0; row < 3; row++) {
        for (int column = 0; column < 4; column++) {
          float value = column == 3 ? inverse.rows[row][3] : 0.0f;
          for (int k = 0; k < 3; k++) {
            value += inverse.rows[row][k] * transform.rows[k][column];
          }
          check(std::abs(value - (row == column ? 1.0f : 0.0f)) < 1e-4f, "the inverse undoes the matrix");
        }
      }
    }
    Transform flat;
    flat.rows[1][1] = 0.0f;
    Transform inverse;
    check(!invert(flat, inverse), "a flat matrix has no inverse");
  }

  void testScene() {
    std::mt19937 random(2);
    Scene scene(40000, 40000);
    check(scene.update().topNodeCount == 0 && scene.getRoot() == kEmptyRef, "an empty scene has no root");
    for (MeshId id = 1; id <= 20; id++) {
      check(scene.setMesh(id, buildMesh(makeTriangles(random, 30 * static_cast<uint32_t>(id), 1.5f))), "a mesh fits");
      scene.setInstance(100 + id, id, makeTransform(random), static_cast<uint32_t>(id));
      scene.setInstance(200 + id, id, makeTransform(random), static_cast<uint32_t>(id));
    }
    Scene::Changes changes = scene.update();
    check(changes.isTopChanged && changes.triangles.size() == 20 && scene.getInstanceCount() == 40, "new meshes are uploaded");
    compareWithBruteForce(scene, random, "40 instances");
    changes = scene.update();
    check(!changes.isTopChanged && changes.triangles.empty() && changes.nodes.empty(), "an unchanged scene uploads nothing");

    // Meshes come and go, and the freed space is used again.
    for (int round = 0; round < 50; round++) {
      const MeshId id = 1 + random() % 20;
      scene.removeMesh(id);
      check(scene.setMesh(id, buildMesh(makeTriangles(random, 10 + random() % 900, 1.0f))), "a replaced mesh fits");
      if (round % 10 == 0) {
        scene.update();
      }
    }
    scene.removeInstance(105);
    scene.removeMesh(6);
    scene.update();
    check(scene.getInstanceCount() == 37, "removed instances and instances of removed meshes are gone");
    compareWithBruteForce(scene, random, "after replacing meshes");

    // Instances of a single frame.
    scene.addFrameInstance(3, makeTransform(random), 77);
    check(scene.update().isTopChanged && scene.getInstanceCount() == 38, "a frame instance joins");
    scene.endFrame();
    check(scene.update().isTopChanged && scene.getInstanceCount() == 37, "a frame instance leaves");
    check(!scene.update().isTopChanged, "then nothing changes");

    // A mesh that does not fit leaves the scene usable.
    check(!scene.setMesh(99, buildMesh(makeTriangles(random, 41000, 0.1f))), "a mesh that is too large is refused");
    scene.update();
    compareWithBruteForce(scene, random, "after refusing a mesh");

    // One instance alone is a leaf without a node over it.
    Scene single(1000, 1000);
    check(single.setMesh(1, buildMesh(makeTriangles(random, 900, 3.0f))), "a single mesh fits");
    single.setInstance(1, 1, Transform(), 0);
    check(single.update().topNodeCount == 0, "a single instance needs no nodes");
    compareWithBruteForce(single, random, "a single instance");
  }
}

namespace {
  void testReadTriangles() {
    // Four corners of a square, 20 bytes apart.
    float vertices[4][5] = { { 0, 0, 0, 9, 9 }, { 1, 0, 0, 9, 9 }, { 0, 1, 0, 9, 9 }, { 1, 1, 0, 9, 9 } };
    const uint16_t list[6] = { 0, 1, 2, 2, 1, 3 };
    const uint32_t outside[6] = { 0, 1, 2, 2, 1, 4 };
    DrawSource source;
    source.positions = vertices;
    source.positionSize = sizeof(vertices);
    source.stride = sizeof(vertices[0]);
    source.vertexCount = 4;
    source.indices = list;
    source.indexSize = sizeof(list);
    source.indexCount = 6;
    std::vector<Triangle> triangles = readTriangles(source);
    check(triangles.size() == 2, "a list of six indices is two triangles");
    check(triangles.size() == 2 && triangles[1].corner[1] == 1.0f && triangles[1].edge1[0] == 1.0f && triangles[1].edge2[0] == 1.0f,
          "corners follow the indices");
    source.indices = outside;
    source.indexSize = sizeof(outside);
    source.hasWideIndices = true;
    check(readTriangles(source).size() == 1, "a triangle with an index outside of the vertices is left out");
    source.indexSize = 5 * sizeof(uint32_t);
    source.indexCount = 1000;
    check(readTriangles(source).size() == 1, "indices end with their buffer");
    source.indices = nullptr;
    source.topology = DrawSource::Topology::Strip;
    check(readTriangles(source).size() == 2, "a strip of four corners is two triangles");
    source.topology = DrawSource::Topology::Fan;
    triangles = readTriangles(source);
    check(triangles.size() == 2 && triangles[1].corner[0] == 0.0f && triangles[1].edge2[0] == 1.0f, "a fan keeps its first corner");
    source.positionSize -= sizeof(vertices[0]);
    check(readTriangles(source).size() == 1, "vertices end with their buffer");
    source.positionSize = 8;
    check(readTriangles(source).empty(), "a buffer without a whole position has no triangles");
    source.positionSize = sizeof(vertices);
    vertices[3][1] = NAN;
    check(readTriangles(source).size() == 1, "a position that is not a number is left out");
  }
}

namespace {
  Bounds makeBounds(const float x, const float y, const float z) {
    Bounds bounds;
    bounds.min[0] = x; bounds.min[1] = y; bounds.min[2] = z;
    bounds.max[0] = x + 1.0f; bounds.max[1] = y + 1.0f; bounds.max[2] = z + 1.0f;
    return bounds;
  }

  void testPlaceTracker() {
    // Looks along z.
    PlaceTracker::View view = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } };
    constexpr uint64_t kWall = 1, kDoor = 2, kWeapon = 3, kStill = 4, kBird = 5;
    PlaceTracker tracker;
    std::optional<PlaceTracker::PlaceId> wall, door;
    uint32_t others = 0;
    size_t removedDoors = 0, removedOthers = 0;
    for (uint32_t round = 1; round <= 40; round++) {
      const float camera[3] = { 0.1f * round, 0.0f, 0.0f };
      const float still[3] = { 0.0f, 0.0f, 0.0f };
      const float noise = (round & 1) != 0 ? 0.004f : -0.004f;
      if (round < 25) {
        const auto place = tracker.report(kWall, round, makeBounds(noise, noise, 8.0f + noise), camera);
        check(!place || !wall, "a place starts to count only once");
        wall = place ? place : wall;
      }
      // The door opens after round 10.
      const auto place = tracker.report(kDoor, round, makeBounds(round <= 10 ? 2.0f : 4.0f, 0.0f, 9.0f), camera);
      door = place && !door ? place : door;
      others += tracker.report(kWeapon, round, makeBounds(camera[0], -0.5f, 0.5f), camera) ? 1 : 0;
      others += tracker.report(kStill, round, makeBounds(0.0f, 3.0f, 9.0f), still) ? 1 : 0;
      others += tracker.report(kBird, round, makeBounds(0.0f, 0.3f * round, 9.0f), camera) ? 1 : 0;
      check(round > 1 || (!wall && !door), "nothing counts after one round");
      for (const PlaceTracker::PlaceId id : tracker.endFrame(round, view)) {
        removedDoors += id == door ? 1 : 0;
        removedOthers += id == door || id == wall ? 0 : 1;
        check(id != door || (round >= 13 && round <= 15), "the closed door is forgotten soon after it opened");
        check(id != wall || round >= 24 + 12, "a wall that is not drawn is kept for a while");
        wall = id == wall ? std::nullopt : wall;
      }
      check(tracker.endFrame(round, view).empty(), "a round is judged once");
      check(round != 20 || (wall && tracker.getPlaceCount() == 2), "the wall and the open door count");
    }
    check(others == 0, "what follows the camera, moves, or was seen from one point only does not count");
    check(removedDoors == 1 && removedOthers == 0 && !wall && tracker.getPlaceCount() == 1, "only the open door is left");

    const float camera[3] = { 0.0f, 0.0f, 0.0f };
    check(!tracker.removeFarthest(camera, 100.0f), "nothing is farther than the limit");
    check(tracker.removeFarthest(camera, 1.0f).has_value() && tracker.getPlaceCount() == 0, "the farthest place is removed");
    const float moved[3] = { 1.0f, 0.0f, 0.0f };
    tracker.report(kWall, 41, makeBounds(0.0f, 0.0f, 8.0f), camera);
    const auto first = tracker.report(kWall, 42, makeBounds(0.0f, 0.0f, 8.0f), moved);
    check(first.has_value(), "a place counts again after it was removed");
    tracker.reject(first.value_or(0), 42);
    check(!tracker.report(kWall, 43, makeBounds(0.0f, 0.0f, 8.0f), moved) && tracker.getPlaceCount() == 0, "a rejected place pauses");
    check(tracker.report(kWall, 62, makeBounds(0.0f, 0.0f, 8.0f), moved).has_value(), "a rejected place is tried again");
    Bounds infinite = makeBounds(0.0f, 0.0f, 0.0f);
    infinite.min[0] = INFINITY;
    check(!tracker.report(kWall, 63, infinite, moved), "empty bounds are no place");
  }

  void testTransformTriangles() {
    std::vector<Triangle> triangles(1);
    triangles[0] = {};
    triangles[0].corner[0] = 1.0f;
    triangles[0].edge1[0] = 2.0f;
    triangles[0].edge2[1] = 3.0f;
    // A quarter turn around z and a step along x.
    Transform transform;
    transform.rows[0][0] = 0.0f;
    transform.rows[1][1] = 0.0f;
    transform.rows[0][1] = -1.0f;
    transform.rows[0][3] = 10.0f;
    transform.rows[1][0] = 1.0f;
    transform.rows[2][2] = 1.0f;
    const Bounds bounds = transformTriangles(triangles, transform);
    check(bounds.min[0] == 7.0f && bounds.max[0] == 10.0f && bounds.min[1] == 1.0f && bounds.max[1] == 3.0f, "bounds follow the moved corners");
    check(triangles[0].corner[1] == 1.0f && triangles[0].edge1[1] == 2.0f && triangles[0].edge2[0] == -3.0f, "edges are turned, not moved");
    transform.rows[0][3] = INFINITY;
    check(transformTriangles(triangles, transform).isEmpty(), "infinite positions give empty bounds");
  }
}

int main() {
  testAllocator();
  testTransforms();
  testMesh();
  testTexcoords();
  testScene();
  testReadTriangles();
  testTransformTriangles();
  testPlaceTracker();
  std::printf("%d checks failed\n", s_failures);
  return s_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
