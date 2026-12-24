#pragma once

#include "drape_frontend/tile_key.hpp"

#include "indexer/scales.hpp"

#include "traffic/speed_groups.hpp"

#include "geometry/mercator.hpp"
#include "geometry/parametrized_segment.hpp"
#include "geometry/point2d.hpp"

#include "std/target_os.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace tomtom_traffic
{

double constexpr kRouteTileMatchDistanceM = 40.0;
double constexpr kRouteTileMinParallelCosine = 0.8;

// Traffic strokes follow the visible style zoom. The source tile zoom may be lower to keep a
// large viewport inside the request budget and must not determine the stroke width.
inline int TrafficLineWidthZoom(int displayZoom, int sourceZoom)
{
  int const zoom = displayZoom > 0 ? displayZoom : sourceZoom;
  return std::clamp(zoom, 1, scales::GetUpperStyleScale());
}

// TomTom's free monthly allowances reset by UTC month. Keep the period in the setting key so a new
// month starts from zero without any explicit cleanup or timer.
inline std::string CurrentTomTomUtcMonth()
{
  std::time_t const now = std::time(nullptr);
  std::tm utc{};
#if defined(OMIM_OS_WINDOWS)
  gmtime_s(&utc, &now);
#else
  gmtime_r(&now, &utc);
#endif
  char buffer[8] = {};
  std::strftime(buffer, sizeof(buffer), "%Y-%m", &utc);
  return buffer;
}

inline std::string TomTomMonthlyQuotaKey(std::string_view prefix, std::string const & utcMonth,
                                         size_t const keyIndex)
{
  return std::string(prefix) + ":" + utcMonth + ":" + std::to_string(keyIndex);
}

// Returns the first key at or after |startIndex| that has used less than |limit| requests this
// month, wrapping around the key list. Keys are filled in order: all of key 1, then key 2, etc.
inline std::optional<size_t> TomTomFirstKeyWithQuota(std::vector<uint32_t> const & used,
                                                     size_t const startIndex, uint32_t const limit)
{
  if (used.empty() || limit == 0)
    return {};
  for (size_t offset = 0; offset < used.size(); ++offset)
  {
    size_t const index = (startIndex + offset) % used.size();
    if (used[index] < limit)
      return index;
  }
  return {};
}

// Tracks the generation of the one request that is allowed to deliver a result for each tile.
// Cancel removes the generation, so a late result from the old request cannot complete a newer one.
// The provider serializes calls with its own mutex; this helper itself is not thread-safe.
class TomTomRequestTracker
{
public:
  uint64_t Start(df::TileKey const & tileKey)
  {
    uint64_t const generation = ++m_nextGeneration;
    m_active[tileKey] = generation;
    return generation;
  }

  bool IsActive(df::TileKey const & tileKey) const { return m_active.count(tileKey) != 0; }

  bool Finish(df::TileKey const & tileKey, uint64_t const generation)
  {
    auto const it = m_active.find(tileKey);
    if (it == m_active.end() || it->second != generation)
      return false;
    m_active.erase(it);
    return true;
  }

  void Cancel(df::TileKey const & tileKey) { m_active.erase(tileKey); }

private:
  std::unordered_map<df::TileKey, uint64_t> m_active;
  uint64_t m_nextGeneration = 0;
};

// Returns the grid tiles crossed by one route segment. This is a line traversal, not the whole
// min/max bounding rectangle: a diagonal segment costs O(dx + dy) tiles instead of O(dx * dy).
// Longitudes are unwrapped first so a route crossing the antimeridian does not walk the world.
inline std::vector<df::TileKey> TomTomRouteTilesForSegment(m2::PointD const & from, m2::PointD const & to,
                                                           int const zoom)
{
  std::vector<df::TileKey> tiles;
  if (zoom <= 0)
    return tiles;

  int const tileCount = 1 << (zoom - 1);
  double const tileSize = mercator::Bounds::kRangeX / tileCount;
  double x0 = from.x / tileSize;
  double y0 = from.y / tileSize;
  double x1 = to.x / tileSize;
  double y1 = to.y / tileSize;

  // Take the short way around the world when the endpoints are on opposite sides of the
  // antimeridian.
  if (x1 - x0 > tileCount / 2.0)
    x1 -= tileCount;
  else if (x1 - x0 < -tileCount / 2.0)
    x1 += tileCount;

  int x = static_cast<int>(std::floor(x0));
  int y = static_cast<int>(std::floor(y0));
  int const endX = static_cast<int>(std::floor(x1));
  int const endY = static_cast<int>(std::floor(y1));

  auto const wrapX = [tileCount](int const tx)
  {
    int wrapped = tx % tileCount;
    if (wrapped < -tileCount / 2)
      wrapped += tileCount;
    else if (wrapped >= tileCount / 2)
      wrapped -= tileCount;
    return wrapped;
  };
  auto const append = [&tiles, &x, &y, zoom, &wrapX] { tiles.emplace_back(wrapX(x), y, zoom); };

  append();
  if (x == endX && y == endY)
    return tiles;

  double const dx = x1 - x0;
  double const dy = y1 - y0;
  int const stepX = dx > 0.0 ? 1 : dx < 0.0 ? -1 : 0;
  int const stepY = dy > 0.0 ? 1 : dy < 0.0 ? -1 : 0;
  // Use a large finite sentinel rather than infinity: the Android build enables -ffast-math,
  // where using infinity is undefined.
  double const kNever = std::numeric_limits<double>::max();
  double const tDeltaX = stepX != 0 ? std::abs(1.0 / dx) : kNever;
  double const tDeltaY = stepY != 0 ? std::abs(1.0 / dy) : kNever;
  double tMaxX = stepX > 0   ? (std::floor(x0) + 1.0 - x0) * tDeltaX
                 : stepX < 0 ? (x0 - std::floor(x0)) * tDeltaX
                             : kNever;
  double tMaxY = stepY > 0   ? (std::floor(y0) + 1.0 - y0) * tDeltaY
                 : stepY < 0 ? (y0 - std::floor(y0)) * tDeltaY
                             : kNever;

  while (x != endX || y != endY)
  {
    if (tMaxX < tMaxY)
    {
      x += stepX;
      tMaxX += tDeltaX;
    }
    else
    {
      y += stepY;
      tMaxY += tDeltaY;
    }
    append();
  }
  return tiles;
}

struct TrafficInterval
{
  double m_start = 0.0;
  double m_end = 0.0;
  traffic::SpeedGroup m_speedGroup = traffic::SpeedGroup::Unknown;
  double m_distanceM = 0.0;
};

inline traffic::SpeedGroup SpeedGroupForTrafficLevel(double trafficLevel)
{
  if (trafficLevel < 0.25)
    return traffic::SpeedGroup::G0;
  if (trafficLevel < 0.55)
    return traffic::SpeedGroup::G1;
  if (trafficLevel < 0.75)
    return traffic::SpeedGroup::G3;
  return traffic::SpeedGroup::G5;
}

// Maps TomTom routing API incident fields to a SpeedGroup for initial display before tiles
// arrive. When the routing response supplies both travelTimeSec and noTrafficTravelTimeSec,
// their ratio gives a per-section relative speed that uses the same thresholds as the tile
// overlay, producing accurate initial colors without any extra API calls. The
// magnitude+category path is a fallback for older or partial responses where times are absent.
inline traffic::SpeedGroup SpeedGroupForRoutingSection(std::string_view simpleCategory,
                                                        double magnitudeOfDelay,
                                                        double travelTimeSec = 0.0,
                                                        double noTrafficTravelTimeSec = 0.0)
{
  if (simpleCategory == "ROAD_CLOSURE")
    return traffic::SpeedGroup::G0;
  if (travelTimeSec > 0.0 && noTrafficTravelTimeSec > 0.0)
    return SpeedGroupForTrafficLevel(noTrafficTravelTimeSec / travelTimeSec);
  if (magnitudeOfDelay >= 3.0)
    return traffic::SpeedGroup::G0;
  if (magnitudeOfDelay == 2.0)
    return traffic::SpeedGroup::G1;
  if (magnitudeOfDelay == 1.0)
    return traffic::SpeedGroup::G3;
  if (simpleCategory == "JAM")
    return traffic::SpeedGroup::G0;
  if (simpleCategory == "HEAVY_TRAFFIC" || simpleCategory == "QUEUE")
    return traffic::SpeedGroup::G1;
  if (simpleCategory == "SLOW_TRAFFIC")
    return traffic::SpeedGroup::G3;
  return traffic::SpeedGroup::G5;
}

inline std::optional<TrafficInterval> GetTrafficInterval(m2::PointD const & routeStart,
                                                          m2::PointD const & routeEnd,
                                                          m2::PointD const & trafficStart,
                                                          m2::PointD const & trafficEnd,
                                                          double trafficLevel, bool oneSide)
{
  m2::PointD const routeDirection = routeEnd - routeStart;
  m2::PointD const trafficDirection = trafficEnd - trafficStart;
  double const routeLengthSq = routeDirection.SquaredLength();
  double const trafficLengthSq = trafficDirection.SquaredLength();
  if (routeLengthSq == 0.0 || trafficLengthSq == 0.0)
    return {};

  double const direction =
      m2::DotProduct(routeDirection, trafficDirection) / std::sqrt(routeLengthSq * trafficLengthSq);
  bool const aligned = oneSide ? direction >= kRouteTileMinParallelCosine
                                : std::abs(direction) >= kRouteTileMinParallelCosine;
  if (!aligned)
    return {};

  auto const projectToRoute = [&](m2::PointD const & point)
  { return m2::DotProduct(point - routeStart, routeDirection) / routeLengthSq; };
  double const start = std::max(0.0, std::min(projectToRoute(trafficStart), projectToRoute(trafficEnd)));
  double const end = std::min(1.0, std::max(projectToRoute(trafficStart), projectToRoute(trafficEnd)));
  if (end - start <= 1e-6)
    return {};

  m2::ParametrizedSegment<m2::PointD> const trafficSegment(trafficStart, trafficEnd);
  m2::PointD const routeMid = routeStart + routeDirection * ((start + end) * 0.5);
  double const distanceM = mercator::DistanceOnEarth(routeMid, trafficSegment.ClosestPointTo(routeMid));
  if (distanceM > kRouteTileMatchDistanceM)
    return {};

  return TrafficInterval{start, end, SpeedGroupForTrafficLevel(trafficLevel), distanceM};
}

}  // namespace tomtom_traffic
