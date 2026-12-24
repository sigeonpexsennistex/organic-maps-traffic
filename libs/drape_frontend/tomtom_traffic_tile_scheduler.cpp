#include "drape_frontend/tomtom_traffic_tile_scheduler.hpp"

#include "base/assert.hpp"

#include <algorithm>
#include <cstdint>

namespace
{
constexpr int kTrafficTilePadding = 1;
constexpr size_t kMaxTrafficTilesPerViewport = 30;

bool IsInCoverage(df::TileKey const & tileKey, df::CoverageResult const & coverage, int zoomLevel)
{
  return static_cast<int>(tileKey.m_zoomLevel) == zoomLevel && tileKey.m_x >= coverage.m_minTileX &&
         tileKey.m_x < coverage.m_maxTileX && tileKey.m_y >= coverage.m_minTileY &&
         tileKey.m_y < coverage.m_maxTileY;
}

int FloorDiv(int value, int divisor)
{
  ASSERT_GREATER(divisor, 0, ());
  if (value >= 0)
    return value / divisor;
  return -(((-value) + divisor - 1) / divisor);
}

df::CoverageResult GetCoverageAtZoom(df::CoverageResult const & viewportCoverage, int viewportZoom, int sourceZoom,
                                     int padding)
{
  if (viewportZoom <= 0 || sourceZoom <= 0 || sourceZoom > viewportZoom)
    return {};
  int const divisor = 1 << (viewportZoom - sourceZoom);
  df::CoverageResult result;
  result.m_minTileX = FloorDiv(viewportCoverage.m_minTileX, divisor) - padding;
  result.m_maxTileX = FloorDiv(viewportCoverage.m_maxTileX + divisor - 1, divisor) + padding;
  result.m_minTileY = FloorDiv(viewportCoverage.m_minTileY, divisor) - padding;
  result.m_maxTileY = FloorDiv(viewportCoverage.m_maxTileY + divisor - 1, divisor) + padding;
  return result;
}

df::CoverageResult GetTrafficCoverage(df::CoverageResult const & viewportCoverage, int viewportZoom, int & sourceZoom)
{
  if (viewportZoom <= 0)
  {
    sourceZoom = 1;
    return {};
  }

  sourceZoom = std::max(1, std::min(viewportZoom, 23));
  for (;;)
  {
    df::CoverageResult const result =
        GetCoverageAtZoom(viewportCoverage, viewportZoom, sourceZoom, kTrafficTilePadding);
    int64_t const count = static_cast<int64_t>(result.m_maxTileX - result.m_minTileX) *
                          static_cast<int64_t>(result.m_maxTileY - result.m_minTileY);
    if (count <= static_cast<int64_t>(kMaxTrafficTilesPerViewport) || sourceZoom <= 1)
      return result;
    --sourceZoom;
  }
}
}  // namespace

namespace df
{
TomTomTrafficTileScheduler::TomTomTrafficTileScheduler(
    MapDataProvider::TTileBackgroundReadFn tileBackgroundReadFn,
    MapDataProvider::TCancelTileBackgroundReadingFn cancelTileBackgroundReadingFn)
  : m_tileBackgroundReadFn(std::move(tileBackgroundReadFn))
  , m_cancelTileBackgroundReadingFn(std::move(cancelTileBackgroundReadingFn))
{
  CHECK(m_tileBackgroundReadFn != nullptr, ());
  CHECK(m_cancelTileBackgroundReadingFn != nullptr, ());
}

void TomTomTrafficTileScheduler::SetEnabled(bool enabled)
{
  if (m_enabled == enabled)
    return;
  m_enabled = enabled;
  if (!enabled)
  {
    Clear();
    return;
  }
  if (m_lastViewportZoomLevel > 0)
    OnUpdateViewport(m_lastViewportCoverage, m_lastViewportZoomLevel);
}

void TomTomTrafficTileScheduler::OnUpdateViewport(CoverageResult const & viewportCoverage, int viewportZoomLevel)
{
  m_lastViewportCoverage = viewportCoverage;
  m_lastViewportZoomLevel = viewportZoomLevel;
  m_lastCoverage = GetTrafficCoverage(viewportCoverage, viewportZoomLevel, m_lastZoomLevel);
  m_visibleCoverage = GetCoverageAtZoom(viewportCoverage, viewportZoomLevel, m_lastZoomLevel, 0);

  if (!m_enabled)
    return;

  for (auto it = m_awaiting.begin(); it != m_awaiting.end();)
  {
    if (IsInCoverage(*it, m_lastCoverage, m_lastZoomLevel))
    {
      ++it;
      continue;
    }

    TileKey const tileKey = *it;
    it = m_awaiting.erase(it);
    m_refreshTiles.erase(tileKey);
    m_refreshingTiles.erase(tileKey);
    m_cancelTileBackgroundReadingFn(tileKey, dp::BackgroundMode::Traffic);
  }

  for (auto it = m_loaded.begin(); it != m_loaded.end();)
  {
    if (IsInCoverage(*it, m_lastCoverage, m_lastZoomLevel))
      ++it;
    else
      it = m_loaded.erase(it);
  }

  for (auto it = m_refreshTiles.begin(); it != m_refreshTiles.end();)
  {
    if (IsInCoverage(*it, m_lastCoverage, m_lastZoomLevel))
      ++it;
    else
      it = m_refreshTiles.erase(it);
  }

  RequestTiles();
}

void TomTomTrafficTileScheduler::RequestTiles()
{
  if (!m_enabled)
    return;

  auto const requestTile = [this](TileKey const & key)
  {
    bool const needsRefresh = m_refreshTiles.count(key) != 0;
    if ((m_loaded.count(key) == 0 || needsRefresh) && m_awaiting.count(key) == 0 &&
        m_refreshingTiles.count(key) == 0 && m_tileBackgroundReadFn(key, dp::BackgroundMode::Traffic))
    {
      m_awaiting.insert(key);
      if (needsRefresh)
        m_refreshingTiles.insert(key);
    }
  };

  auto const requestCoverage = [&requestTile, this](CoverageResult const & coverage, bool skipVisible)
  {
    for (int x = coverage.m_minTileX; x < coverage.m_maxTileX; ++x)
    {
      for (int y = coverage.m_minTileY; y < coverage.m_maxTileY; ++y)
      {
        TileKey const key(x, y, static_cast<uint8_t>(m_lastZoomLevel));
        if (m_visibleCoverage.m_minTileX == m_visibleCoverage.m_maxTileX || !skipVisible ||
            !IsInCoverage(key, m_visibleCoverage, m_lastZoomLevel))
        {
          requestTile(key);
        }
      }
    }
  };

  requestCoverage(m_visibleCoverage, false /* skipVisible */);
  requestCoverage(m_lastCoverage, true /* skipVisible */);
}

void TomTomTrafficTileScheduler::RefreshTrafficTiles()
{
  if (!m_enabled || m_lastZoomLevel <= 0)
    return;

  m_refreshTiles.clear();
  m_refreshingTiles.clear();
  for (int x = m_lastCoverage.m_minTileX; x < m_lastCoverage.m_maxTileX; ++x)
  {
    for (int y = m_lastCoverage.m_minTileY; y < m_lastCoverage.m_maxTileY; ++y)
      m_refreshTiles.emplace(x, y, static_cast<uint8_t>(m_lastZoomLevel));
  }
  RequestTiles();
}

void TomTomTrafficTileScheduler::RetryTrafficTiles()
{
  RequestTiles();
}

void TomTomTrafficTileScheduler::OnTileReady(TileKey const & tileKey)
{
  // Route-tile requests also go through the same provider and deliver this notification. Only
  // viewport-tile requests belong to this scheduler.
  if (m_awaiting.erase(tileKey) == 0)
    return;
  m_refreshTiles.erase(tileKey);
  m_refreshingTiles.erase(tileKey);
  m_loaded.insert(tileKey);
}

void TomTomTrafficTileScheduler::Clear()
{
  for (TileKey const & tileKey : m_awaiting)
    m_cancelTileBackgroundReadingFn(tileKey, dp::BackgroundMode::Traffic);
  m_awaiting.clear();
  m_refreshTiles.clear();
  m_refreshingTiles.clear();
  m_loaded.clear();
}
}  // namespace df
