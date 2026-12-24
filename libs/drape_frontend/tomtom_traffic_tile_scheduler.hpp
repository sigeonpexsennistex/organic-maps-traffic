#pragma once

#include "drape_frontend/map_data_provider.hpp"
#include "drape_frontend/tile_utils.hpp"

#include <unordered_set>

namespace df
{
// Requests and refreshes the vector traffic tiles that intersect the viewport. The decoded tiles
// are drawn by DrapeApi, so this scheduler owns no textures or image bindings: it only tracks
// which requests are outstanding and which tiles are ready for the current viewport.
class TomTomTrafficTileScheduler final
{
public:
  TomTomTrafficTileScheduler(MapDataProvider::TTileBackgroundReadFn tileBackgroundReadFn,
                             MapDataProvider::TCancelTileBackgroundReadingFn cancelTileBackgroundReadingFn);

  void SetEnabled(bool enabled);
  bool IsEnabled() const { return m_enabled; }

  void OnUpdateViewport(CoverageResult const & viewportCoverage, int viewportZoomLevel);
  // Marks current coverage for replacement and requests it again.
  void RefreshTrafficTiles();
  // Requests only the tiles not already loaded/outstanding; safe to call every two seconds.
  void RetryTrafficTiles();
  void OnTileReady(TileKey const & tileKey);
  void Clear();

private:
  void RequestTiles();

  MapDataProvider::TTileBackgroundReadFn m_tileBackgroundReadFn;
  MapDataProvider::TCancelTileBackgroundReadingFn m_cancelTileBackgroundReadingFn;

  bool m_enabled = false;
  std::unordered_set<TileKey> m_awaiting;
  std::unordered_set<TileKey> m_refreshTiles;
  std::unordered_set<TileKey> m_refreshingTiles;
  std::unordered_set<TileKey> m_loaded;

  CoverageResult m_lastViewportCoverage;
  CoverageResult m_lastCoverage;
  CoverageResult m_visibleCoverage;
  int m_lastViewportZoomLevel = 0;
  int m_lastZoomLevel = 0;
};
}  // namespace df
