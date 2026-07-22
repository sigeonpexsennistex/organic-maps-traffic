#pragma once

#include "drape_frontend/tile_key.hpp"

#include "drape/drape_global.hpp"

#include "geometry/rect2d.hpp"

#include <functional>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

// Fetches TomTom Traffic Flow vector tiles directly on the device. TomTom marks these responses
// no-store, so this provider deliberately has no disk or HTTP cache. The request counter is
// persisted by day and is charged before every HTTP attempt, which makes the local 43,200/day
// safety cap hold across process restarts as well as network failures.
struct TomTomTrafficLine
{
  std::vector<m2::PointD> m_points;
  double m_trafficLevel = 1.0;
  std::string m_roadType;
  bool m_oneSide = false;
  bool m_leftHandTraffic = false;
};

class TomTomTrafficTileProvider
{
public:
  static constexpr uint32_t kMaxTilesPerBatch = 60;
  static constexpr uint32_t kMaxTilesPerDay = 86400;

  using TReadyFn =
      std::function<void(df::TileKey const & tileKey, dp::BackgroundMode mode, std::string const & imageUid,
                         uint32_t width, uint32_t height, m2::RectF const & rect, std::vector<uint8_t> && rgba)>;
  using TVectorReadyFn = std::function<void(df::TileKey const & tileKey, std::vector<TomTomTrafficLine> && lines)>;

  TomTomTrafficTileProvider(TReadyFn onReady, TVectorReadyFn onVectorReady);

  void SetApiKey(std::string apiKey);
  void SetFallbackApiKey(std::string apiKey);
  bool HasApiKey() const;

  // Starts a request only when the currently-open minute batch still has capacity and the persisted
  // daily cap has not been reached.  A rejected request returns false so the renderer may retry it
  // on the next minute tick.
  bool RequestTile(df::TileKey const & tileKey, dp::BackgroundMode mode);
  void CancelTile(df::TileKey const & tileKey, dp::BackgroundMode mode);

private:
  bool ReserveRequestLocked();
  bool IsActive(df::TileKey const & tileKey) const;
  bool DropActive(df::TileKey const & tileKey);

  void TrySwitchToFallbackKey();

  TReadyFn const m_onReady;
  TVectorReadyFn const m_onVectorReady;
  mutable std::mutex m_mutex;
  std::string m_apiKey;
  std::string m_fallbackApiKey;
  std::unordered_set<df::TileKey> m_active;
  int64_t m_batchStartSeconds = 0;
  int64_t m_lastRequestSeconds = 0;
  uint32_t m_batchCount = 0;
};
