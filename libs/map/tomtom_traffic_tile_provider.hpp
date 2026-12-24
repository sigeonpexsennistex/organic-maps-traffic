#pragma once

#include "map/tomtom_traffic_helpers.hpp"

#include "drape_frontend/tile_key.hpp"

#include "drape/drape_global.hpp"

#include "geometry/rect2d.hpp"

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <cstddef>

// Fetches TomTom Traffic Flow relative vector tiles (PBF/MVT) directly on the device. TomTom marks
// these responses no-store, so this provider deliberately has no disk or HTTP cache. Requests are
// counted per API key and UTC month, and each counter is charged before its HTTP attempt, so the
// local allowance holds across process restarts as well as network failures.
struct TomTomTrafficLine
{
  std::vector<m2::PointD> m_points;
  double m_trafficLevel = 1.0;
  std::string m_roadType;
  bool m_oneSide = false;
  bool m_leftHandTraffic = false;
};

namespace tomtom_traffic
{
// Thin test seam for the MVT parser; the production path calls the internal parser directly.
bool ParseTrafficVectorTileForTests(std::string_view data, df::TileKey const & tileKey,
                                    std::vector<TomTomTrafficLine> & lines);
}  // namespace tomtom_traffic

class TomTomTrafficTileProvider
{
public:
  // Three API keys give three times the monthly allowance, so accept three times as many tile
  // requests per minute as the original single-key budget.
  static constexpr uint32_t kMaxTilesPerBatch = 180;
  static constexpr uint32_t kMaxRequestsPerSecond = 10;
  // TomTom's Traffic Flow & Incidents Vector Tiles free allowance is 200,000 requests per API key
  // per month (checked 2026-12-23). Stop 10,000 below it per key for unexpected retries.
  static constexpr uint32_t kMaxTilesPerKeyPerMonth = 190000;

  using TVectorReadyFn = std::function<void(df::TileKey const & tileKey, std::vector<TomTomTrafficLine> && lines)>;

  explicit TomTomTrafficTileProvider(TVectorReadyFn onVectorReady);

  void SetApiKeys(std::vector<std::string> keys);
  bool HasApiKey() const;

  // Starts a request only when the currently-open minute batch still has capacity and at least one
  // API key has monthly quota remaining. A rejected request returns false so the renderer may retry
  // it later. The per-second cap and the per-minute batch cap both apply to map and route tiles.
  bool RequestTile(df::TileKey const & tileKey, dp::BackgroundMode mode, bool forRoute = false);
  void CancelTile(df::TileKey const & tileKey, dp::BackgroundMode mode);

private:
  bool ReserveRequestLocked(size_t & keyIndex);
  bool IsActive(df::TileKey const & tileKey) const;
  bool DropActive(df::TileKey const & tileKey, uint64_t requestGeneration);
  void HandleRateLimit(size_t failedKeyIndex);

  TVectorReadyFn const m_onVectorReady;
  mutable std::mutex m_mutex;
  std::vector<std::string> m_apiKeys;
  size_t m_activeKeyIndex = 0;
  tomtom_traffic::TomTomRequestTracker m_requestTracker;
  int64_t m_batchStartSeconds = 0;
  uint32_t m_batchCount = 0;
  int64_t m_secondStartSeconds = 0;
  uint32_t m_secondCount = 0;
};
