#pragma once

#include "drape_frontend/tile_key.hpp"

#include "indexer/scales.hpp"

#include "traffic/speed_groups.hpp"


#include "std/target_os.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace tomtom_traffic
{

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

// Maps TomTom routing API section fields to a SpeedGroup for the route line. When the routing
// response supplies both travelTimeSec and noTrafficTravelTimeSec, their ratio is the section's
// relative speed and uses the same thresholds as the map overlay. The magnitude+category path is
// a fallback for older or partial responses where times are absent.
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

}  // namespace tomtom_traffic
