#pragma once

#include "traffic/speed_groups.hpp"

#include "geometry/mercator.hpp"
#include "geometry/parametrized_segment.hpp"
#include "geometry/point2d.hpp"

#include "std/target_os.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tomtom_traffic
{

double constexpr kRouteTileMatchDistanceM = 40.0;
double constexpr kRouteTileMinParallelCosine = 0.8;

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
