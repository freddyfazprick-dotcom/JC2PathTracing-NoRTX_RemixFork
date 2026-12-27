#include "rtx_software_capture.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace dxvk::softwareRt {

  namespace {
    float getDistance(const Bounds& bounds, const float (&point)[3]) {
      float sum = 0.0f;
      for (uint32_t i = 0; i < 3; i++) {
        const float outside = std::max({ bounds.min[i] - point[i], point[i] - bounds.max[i], 0.0f });
        sum += outside * outside;
      }
      return std::sqrt(sum);
    }

    float getSize(const Bounds& bounds) {
      return std::max({ bounds.max[0] - bounds.min[0], bounds.max[1] - bounds.min[1], bounds.max[2] - bounds.min[2] });
    }

    // Positions come from the clip space of a shader, which is less exact farther away.
    float getTolerance(const Bounds& bounds, const float (&cameraPosition)[3]) {
      return 0.002f * getSize(bounds) + 0.002f * getDistance(bounds, cameraPosition);
    }

    bool isSame(const Bounds& a, const Bounds& b, const float tolerance) {
      for (uint32_t i = 0; i < 3; i++) {
        if (std::abs(a.min[i] - b.min[i]) > tolerance || std::abs(a.max[i] - b.max[i]) > tolerance) {
          return false;
        }
      }
      return true;
    }

    // Whether the middle is well inside of the picture, where a draw cannot be missing because it is out of sight.
    bool isInPicture(const Bounds& bounds, const PlaceTracker::View& view) {
      const auto project = [&](const float (&row)[4]) {
        float result = row[3];
        for (uint32_t i = 0; i < 3; i++) {
          result += row[i] * 0.5f * (bounds.min[i] + bounds.max[i]);
        }
        return result;
      };
      const float w = project(view.clipW);
      return w > 0.0f && std::abs(project(view.clipX)) < 0.8f * w && std::abs(project(view.clipY)) < 0.8f * w;
    }
  }

  Bounds transformTriangles(std::vector<Triangle>& triangles, const Transform& transform) {
    Bounds bounds;
    for (Triangle& triangle : triangles) {
      const Triangle source = triangle;
      for (uint32_t row = 0; row < 3; row++) {
        const auto rotate = [&](const float (&vector)[3]) {
          return transform.rows[row][0] * vector[0] + transform.rows[row][1] * vector[1] + transform.rows[row][2] * vector[2];
        };
        triangle.corner[row] = rotate(source.corner) + transform.rows[row][3];
        triangle.edge1[row] = rotate(source.edge1);
        triangle.edge2[row] = rotate(source.edge2);
        const float corners[3] = { triangle.corner[row], triangle.corner[row] + triangle.edge1[row], triangle.corner[row] + triangle.edge2[row] };
        for (const float corner : corners) {
          if (!std::isfinite(corner)) {
            return Bounds();
          }
          bounds.min[row] = std::min(bounds.min[row], corner);
          bounds.max[row] = std::max(bounds.max[row], corner);
        }
      }
    }
    return bounds;
  }

  std::optional<PlaceTracker::PlaceId> PlaceTracker::report(const uint64_t shapeId, const uint32_t round, const Bounds& bounds,
                                                            const float (&cameraPosition)[3]) {
    if (bounds.isEmpty()) {
      return std::nullopt;
    }
    Shape& shape = m_shapes[shapeId];
    shape.lastRound = round;
    const float tolerance = getTolerance(bounds, cameraPosition);
    for (Place& place : shape.places) {
      if (!isSame(place.bounds, bounds, tolerance)) {
        continue;
      }
      place.lastRound = round;
      float cameraDistance = 0.0f;
      for (uint32_t i = 0; i < 3; i++) {
        cameraDistance = std::max(cameraDistance, std::abs(place.cameraPosition[i] - cameraPosition[i]));
      }
      if (place.isCounted || round == place.firstRound || round < place.rejectedUntil || cameraDistance <= 2.0f * tolerance) {
        return std::nullopt;
      }
      place.isCounted = true;
      m_counted++;
      return place.id;
    }

    Place place = {};
    place.id = ++m_lastId;
    place.bounds = bounds;
    std::copy(std::begin(cameraPosition), std::end(cameraPosition), place.cameraPosition);
    place.firstRound = round;
    place.lastRound = round;
    shape.places.push_back(place);
    return std::nullopt;
  }

  void PlaceTracker::reject(const PlaceId id, const uint32_t round) {
    constexpr uint32_t kPause = 20;
    for (auto& [shapeId, shape] : m_shapes) {
      for (Place& place : shape.places) {
        if (place.id == id && place.isCounted) {
          place.isCounted = false;
          place.rejectedUntil = round + kPause;
          m_counted--;
          return;
        }
      }
    }
  }

  std::vector<PlaceTracker::PlaceId> PlaceTracker::endFrame(const uint32_t round, const View& view) {
    // Results are some frames late, so a round is only judged after the next one.
    constexpr uint32_t kMovedRounds = 3;
    constexpr uint32_t kNotDrawnRounds = 12;
    constexpr uint32_t kOutOfSightRounds = 200;
    std::vector<PlaceId> removed;
    if (round == m_round) {
      return removed;
    }
    m_round = round;

    for (auto shape = m_shapes.begin(); shape != m_shapes.end();) {
      std::vector<Place>& places = shape->second.places;
      // While the shape is still drawn, a place without it means that it moved.
      const bool isDrawn = round - shape->second.lastRound < kMovedRounds;
      places.erase(std::remove_if(places.begin(), places.end(), [&](const Place& place) {
        const uint32_t age = round - place.lastRound;
        const uint32_t keptRounds = !place.isCounted ? kMovedRounds : !isInPicture(place.bounds, view) ? kOutOfSightRounds
          : isDrawn ? kMovedRounds : kNotDrawnRounds;
        if (age <= keptRounds) {
          return false;
        }
        if (place.isCounted) {
          m_counted--;
          removed.push_back(place.id);
        }
        return true;
      }), places.end());
      shape = places.empty() ? m_shapes.erase(shape) : std::next(shape);
    }
    return removed;
  }

  std::optional<PlaceTracker::PlaceId> PlaceTracker::removeFarthest(const float (&cameraPosition)[3], const float distance) {
    Shape* farthestShape = nullptr;
    size_t farthestIndex = 0;
    float farthest = distance;
    for (auto& [shapeId, shape] : m_shapes) {
      for (size_t i = 0; i < shape.places.size(); i++) {
        const float placeDistance = shape.places[i].isCounted ? getDistance(shape.places[i].bounds, cameraPosition) : 0.0f;
        if (placeDistance > farthest) {
          farthest = placeDistance;
          farthestShape = &shape;
          farthestIndex = i;
        }
      }
    }
    if (farthestShape == nullptr) {
      return std::nullopt;
    }
    const PlaceId id = farthestShape->places[farthestIndex].id;
    farthestShape->places.erase(farthestShape->places.begin() + farthestIndex);
    m_counted--;
    return id;
  }

  void PlaceTracker::clear() {
    m_shapes.clear();
    m_counted = 0;
  }

}
