#pragma once

#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

#include "rtx_software_scene.h"

namespace dxvk::softwareRt {

  // Bounds of the triangles after they were moved. Not a number or infinite positions give empty bounds.
  Bounds transformTriangles(std::vector<Triangle>& triangles, const Transform& transform);

  // Decides which geometry out of vertex shaders belongs to the solid, unmoving world.
  //
  // Only the shader knows where it places a draw, and the results arrive in rounds: a round looks at every draw once, spread
  // over some frames. A place is a shape at a position. It counts once two rounds found it unchanged while the camera moved,
  // which leaves out what moves by itself and what moves with the camera, like a weapon in the hand or the sky.
  class PlaceTracker {
  public:
    using PlaceId = uint64_t;

    // Rows of the matrix from world to clip space, for column vectors. In the picture, x and y are between -w and w.
    struct View {
      float clipX[4];
      float clipY[4];
      float clipW[4];
    };

    // Returns the place if it counts from now on. The caller adds its geometry, or calls reject.
    std::optional<PlaceId> report(uint64_t shape, uint32_t round, const Bounds& bounds, const float (&cameraPosition)[3]);
    // There is no space for this place, so it is not tried again for some rounds.
    void reject(PlaceId place, uint32_t round);

    // Forgets places that are gone, and returns those that counted. Does nothing within a round.
    std::vector<PlaceId> endFrame(uint32_t round, const View& view);
    // Forgets the place farthest from the camera, if one is farther than this distance.
    std::optional<PlaceId> removeFarthest(const float (&cameraPosition)[3], float distance);
    void clear();

    size_t getPlaceCount() const { return m_counted; }

  private:
    struct Place {
      PlaceId id;
      Bounds bounds;
      float cameraPosition[3];
      uint32_t firstRound;
      uint32_t lastRound;
      bool isCounted = false;
      uint32_t rejectedUntil = 0;
    };

    struct Shape {
      std::vector<Place> places;
      uint32_t lastRound = 0;
    };

    std::unordered_map<uint64_t, Shape> m_shapes;
    PlaceId m_lastId = 0xc4a7000000000000ull;
    uint32_t m_round = 0;
    size_t m_counted = 0;
  };

}
