#include "drape_frontend/tile_background_renderer.hpp"

#include "drape_frontend/render_state_extension.hpp"

#include "base/logging.hpp"

#include <algorithm>

namespace df
{
namespace
{
// Max number of refcount==0 images kept alive in the LRU before their texture slots are recycled.
constexpr size_t kMaxUnreferencedImages = 16;
// Keep one traffic tile beyond every edge of the visible map. The next short pan is already in
// GPU memory instead of briefly showing an empty overlay while a network request is in flight.
constexpr int kTrafficTilePadding = 1;
constexpr size_t kMaxTrafficFallbackTiles = 30;

// A tile is "wanted" iff it is in the current coverage rect at the current zoom. Background tiles
// are keyed solely by (x, y, zoom) — there is no generation — so the viewport coverage is the single
// source of truth; we don't consult the vector pipeline's |tilesToDelete|.
bool IsInCoverage(TileKey const & tileKey, CoverageResult const & coverage, int currentZoomLevel)
{
  return static_cast<int>(tileKey.m_zoomLevel) == currentZoomLevel && tileKey.m_x >= coverage.m_minTileX &&
         tileKey.m_x < coverage.m_maxTileX && tileKey.m_y >= coverage.m_minTileY && tileKey.m_y < coverage.m_maxTileY;
}

int FloorDiv(int value, int divisor)
{
  ASSERT_GREATER(divisor, 0, ());
  if (value >= 0)
    return value / divisor;
  return -(((-value) + divisor - 1) / divisor);
}

CoverageResult GetCoverageAtZoom(CoverageResult const & viewportCoverage, int viewportZoom, int sourceZoom,
                                 int padding)
{
  // The traffic switch can be restored before the renderer receives its first viewport. There is
  // no tile grid to calculate at that point; wait for the first real viewport instead of shifting
  // by a negative zoom difference.
  if (viewportZoom <= 0 || sourceZoom <= 0 || sourceZoom > viewportZoom)
    return {};
  int const divisor = 1 << (viewportZoom - sourceZoom);
  CoverageResult result;
  result.m_minTileX = FloorDiv(viewportCoverage.m_minTileX, divisor) - padding;
  result.m_maxTileX = FloorDiv(viewportCoverage.m_maxTileX + divisor - 1, divisor) + padding;
  result.m_minTileY = FloorDiv(viewportCoverage.m_minTileY, divisor) - padding;
  result.m_maxTileY = FloorDiv(viewportCoverage.m_maxTileY + divisor - 1, divisor) + padding;
  return result;
}

CoverageResult GetTrafficCoverage(CoverageResult const & viewportCoverage, int viewportZoom, int & sourceZoom)
{
  if (viewportZoom <= 0)
  {
    sourceZoom = 1;
    return {};
  }

  // Organic Maps' zoom is one above standard XYZ zoom. Start at the user's detail level (up to
  // TomTom's vector endpoint maximum), then lower it until the whole visible rectangle fits the
  // hard 30-tile batch limit. The native renderer draws the decoded lines at their real positions.
  sourceZoom = std::max(1, std::min(viewportZoom, 23));
  for (;;)
  {
    CoverageResult const result = GetCoverageAtZoom(viewportCoverage, viewportZoom, sourceZoom, kTrafficTilePadding);
    int64_t const count = static_cast<int64_t>(result.m_maxTileX - result.m_minTileX) *
                          static_cast<int64_t>(result.m_maxTileY - result.m_minTileY);
    if (count <= 30 || sourceZoom <= 1)
      return result;
    --sourceZoom;
  }
}
}  // namespace

TileBackgroundRenderer::TileBackgroundRenderer(
    MapDataProvider::TTileBackgroundReadFn tileBackgroundReadFn,
    MapDataProvider::TCancelTileBackgroundReadingFn cancelTileBackgroundReadingFn, dp::BackgroundMode currentMode,
    DepthLayer depthLayer)
  : m_tileBackgroundReadFn(std::move(tileBackgroundReadFn))
  , m_cancelTileBackgroundReadingFn(std::move(cancelTileBackgroundReadingFn))
  , m_currentMode(currentMode)
  , m_state(CreateRenderState(gpu::Program::TileBackground, depthLayer))
  , m_stateArray(CreateRenderState(gpu::Program::TileBackgroundArray, depthLayer))
  , m_instancing(std::make_unique<dp::Instancing>())
{
  CHECK(m_tileBackgroundReadFn != nullptr, ());
  CHECK(m_cancelTileBackgroundReadingFn != nullptr, ());
  m_enabled = currentMode != dp::BackgroundMode::Traffic;

  // Blending is enabled so raster tiles with transparent areas (e.g. partial/overview tiles with
  // a tRNS palette) let the map below show through instead of compositing as opaque black.
  m_state.SetBlending(dp::Blending(true /* isEnabled */));
  m_state.SetDepthTestEnabled(false);

  m_stateArray.SetBlending(dp::Blending(true /* isEnabled */));
  m_stateArray.SetDepthTestEnabled(false);
}

void TileBackgroundRenderer::OnUpdateViewport(ref_ptr<dp::GraphicsContext> context, CoverageResult const & coverage,
                                              int currentZoomLevel)
{
  m_lastViewportCoverage = coverage;
  m_lastViewportZoomLevel = currentZoomLevel;
  if (m_currentMode == dp::BackgroundMode::Traffic)
  {
    m_lastCoverage = GetTrafficCoverage(coverage, currentZoomLevel, m_lastCurrentZoomLevel);
    m_visibleTrafficCoverage =
        GetCoverageAtZoom(coverage, currentZoomLevel, m_lastCurrentZoomLevel, 0 /* no prefetch padding */);
  }
  else
  {
    m_lastCoverage = coverage;
    m_lastCurrentZoomLevel = currentZoomLevel;
  }

  if (m_currentMode == dp::BackgroundMode::Default || !m_enabled)
    return;

  if (context == nullptr)
    return;

  // Keep background state tied to the current viewport. Sweep both awaiting reads and live bindings
  // so tiles that scrolled out of the coverage are cancelled / released (their image refcounts fall
  // back into the unreferenced LRU), regardless of how the viewport changed.
  for (auto it = m_awaitingTiles.begin(); it != m_awaitingTiles.end();)
  {
    if (IsInCoverage(*it, m_lastCoverage, m_lastCurrentZoomLevel))
    {
      ++it;
      continue;
    }

    TileKey const tileKey = *it;
    it = m_awaitingTiles.erase(it);
    m_refreshTiles.erase(tileKey);
    m_refreshingTiles.erase(tileKey);
    m_cancelTileBackgroundReadingFn(tileKey, m_currentMode);
  }

  for (auto it = m_tiles.begin(); it != m_tiles.end();)
  {
    // When viewport geometry changes enough to choose a different source zoom, retain the prior
    // traffic frame as a fallback. It is drawn beneath the current zoom until its replacement has
    // arrived, instead of flashing transparent while the network catches up.
    if (IsInCoverage(it->first, m_lastCoverage, m_lastCurrentZoomLevel) ||
        (m_currentMode == dp::BackgroundMode::Traffic &&
         static_cast<int>(it->first.m_zoomLevel) != m_lastCurrentZoomLevel))
    {
      ++it;
      continue;
    }

    TileKey const tileKey = it->first;
    ++it;
    m_refreshTiles.erase(tileKey);
    m_refreshingTiles.erase(tileKey);
    ReleaseTileBinding(context, tileKey);
  }

  // Request visible traffic before the prefetch rim. With the rate-limited provider this makes the
  // part of the map under the user's finger appear first, then fills the one-tile safety buffer.
  // The image cache (m_images / unreferenced LRU) is keyed by image uid, which the caller controls,
  // so we always defer the cache check to the read function side: if the image is still alive, the
  // backend's AssignTileBackgroundImage path will dedupe it.
  //
  // Mark a tile as awaiting only after the provider accepts the request. Providers may decline
  // synchronously (unsupported zoom, outside coverage, or failed task posting). If such tiles were
  // inserted into m_awaitingTiles, they would stay there forever because no result or cancellation
  // callback will arrive to erase them.
  auto const requestTile = [this](TileKey const & key)
  {
    bool const needsRefresh = m_refreshTiles.count(key) != 0;
    if ((m_tiles.count(key) == 0 || needsRefresh) && m_awaitingTiles.count(key) == 0 &&
        m_refreshingTiles.count(key) == 0 && m_tileBackgroundReadFn(key, m_currentMode))
    {
      m_awaitingTiles.insert(key);
      if (needsRefresh)
        m_refreshingTiles.insert(key);
    }
  };
  auto const requestCoverage = [&requestTile, this](CoverageResult const & requestedCoverage, bool skipVisible)
  {
    for (int x = requestedCoverage.m_minTileX; x < requestedCoverage.m_maxTileX; ++x)
    {
      for (int y = requestedCoverage.m_minTileY; y < requestedCoverage.m_maxTileY; ++y)
      {
        TileKey const key(x, y, static_cast<uint8_t>(m_lastCurrentZoomLevel));
        if (!skipVisible || !IsInCoverage(key, m_visibleTrafficCoverage, m_lastCurrentZoomLevel))
          requestTile(key);
      }
    }
  };
  if (m_currentMode == dp::BackgroundMode::Traffic)
  {
    requestCoverage(m_visibleTrafficCoverage, false /* skipVisible */);
    requestCoverage(m_lastCoverage, true /* skipVisible */);
  }
  else
  {
    requestCoverage(m_lastCoverage, false /* skipVisible */);
  }

  // Keep only one prior source-zoom frame. That is enough to bridge a zoom-level transition while
  // putting a firm bound on retained traffic textures during long map browsing sessions.
  if (m_currentMode == dp::BackgroundMode::Traffic)
  {
    size_t fallbackCount = 0;
    for (auto const & [tileKey, binding] : m_tiles)
      fallbackCount += static_cast<int>(tileKey.m_zoomLevel) != m_lastCurrentZoomLevel;
    while (fallbackCount > kMaxTrafficFallbackTiles)
    {
      auto fallback = std::find_if(m_tiles.begin(), m_tiles.end(), [this](auto const & item)
      { return static_cast<int>(item.first.m_zoomLevel) != m_lastCurrentZoomLevel; });
      if (fallback == m_tiles.end())
        break;
      TileKey const tileKey = fallback->first;
      ReleaseTileBinding(context, tileKey);
      --fallbackCount;
    }
  }
}

void TileBackgroundRenderer::AssignTileBackgroundImage(ref_ptr<dp::GraphicsContext> context, std::string const & uid,
                                                       ref_ptr<dp::TexturePool> texturePool,
                                                       dp::TexturePool::TextureId textureId, dp::BackgroundMode mode)
{
  if (context == nullptr)
    return;

  // Mode mismatch — drop the texture immediately.
  if (mode != m_currentMode)
  {
    texturePool->ReleaseTexture(context, textureId);
    return;
  }

  // Dedupe: if the image is already registered (live or in the LRU), discard the redundant upload.
  if (m_images.find(uid) != m_images.end())
  {
    texturePool->ReleaseTexture(context, textureId);
    return;
  }

  m_images.emplace(uid, ImageInfo{texturePool, textureId, mode, 0});
  m_unreferencedLRU.push_back(uid);

  // Recycle the oldest unreferenced image if the LRU is over budget.
  while (m_unreferencedLRU.size() > kMaxUnreferencedImages)
  {
    auto const & oldest = m_unreferencedLRU.front();
    auto it = m_images.find(oldest);
    if (it != m_images.end())
    {
      it->second.m_texturePool->ReleaseTexture(context, it->second.m_textureId);
      m_images.erase(it);
    }
    m_unreferencedLRU.pop_front();
  }
}

void TileBackgroundRenderer::SetTileBackgroundData(ref_ptr<dp::GraphicsContext> context, TileKey const & tileKey,
                                                   std::string const & imageUid, m2::RectF const & rect)
{
  if (context == nullptr)
    return;

  m_awaitingTiles.erase(tileKey);
  m_refreshTiles.erase(tileKey);
  m_refreshingTiles.erase(tileKey);

  // The provider is asynchronous: a placeholder/final result may arrive after the tile was swept
  // from the viewport. Use the same visible-tile predicate as the viewport update (it also covers
  // the zoom check) so clipped tiles are not resurrected after cancellation.
  if (!IsInCoverage(tileKey, m_lastCoverage, m_lastCurrentZoomLevel))
    return;

  auto imageIt = m_images.find(imageUid);
  if (imageIt == m_images.end())
  {
    LOG(LWARNING, ("SetTileBackgroundData: unknown image uid", imageUid, "for tile", tileKey.Coord2String()));
    return;
  }

  // Image must match the current background mode.
  if (imageIt->second.m_mode != m_currentMode)
    return;

  // If the tile was already bound, release the previous image first.
  auto tileIt = m_tiles.find(tileKey);
  if (tileIt != m_tiles.end())
  {
    if (tileIt->second.m_imageUid == imageUid)
    {
      tileIt->second.m_rect = rect;
      return;
    }
    ReleaseImageRef(context, tileIt->second.m_imageUid);
  }

  m_tiles[tileKey] = TileBinding{imageUid, rect};
  AcquireImageRef(imageUid);

  // Default background tiles are replaced wholesale across a zoom change. Traffic retains one
  // previous source-zoom frame so it can cover the map until fresh traffic tiles are ready.
  if (m_currentMode != dp::BackgroundMode::Traffic)
  {
    auto it = m_tiles.begin();
    while (it != m_tiles.end())
    {
      if (it->first.m_zoomLevel != tileKey.m_zoomLevel)
      {
        ReleaseImageRef(context, it->second.m_imageUid);
        it = m_tiles.erase(it);
      }
      else
      {
        ++it;
      }
    }
  }
}

void TileBackgroundRenderer::OnTrafficTileReady(TileKey const & tileKey)
{
  m_awaitingTiles.erase(tileKey);
  m_refreshTiles.erase(tileKey);
  m_refreshingTiles.erase(tileKey);
}

void TileBackgroundRenderer::AcquireImageRef(std::string const & uid)
{
  auto it = m_images.find(uid);
  if (it == m_images.end())
    return;

  if (it->second.m_refCount == 0)
    m_unreferencedLRU.remove(uid);

  ++it->second.m_refCount;
}

void TileBackgroundRenderer::ReleaseImageRef(ref_ptr<dp::GraphicsContext> context, std::string const & uid)
{
  auto it = m_images.find(uid);
  if (it == m_images.end())
    return;

  CHECK_GREATER(it->second.m_refCount, 0, ());
  if (--it->second.m_refCount == 0)
  {
    m_unreferencedLRU.push_back(uid);
    while (m_unreferencedLRU.size() > kMaxUnreferencedImages)
    {
      auto const & oldest = m_unreferencedLRU.front();
      auto oldestIt = m_images.find(oldest);
      if (oldestIt != m_images.end())
      {
        oldestIt->second.m_texturePool->ReleaseTexture(context, oldestIt->second.m_textureId);
        m_images.erase(oldestIt);
      }
      m_unreferencedLRU.pop_front();
    }
  }
}

void TileBackgroundRenderer::ReleaseTileBinding(ref_ptr<dp::GraphicsContext> context, TileKey const & tileKey)
{
  auto it = m_tiles.find(tileKey);
  if (it == m_tiles.end())
    return;

  ReleaseImageRef(context, it->second.m_imageUid);
  m_tiles.erase(it);
}

void TileBackgroundRenderer::Render(ref_ptr<dp::GraphicsContext> context, ref_ptr<gpu::ProgramManager> mng,
                                    ScreenBase const & screen, int zoomLevel, FrameValues const & frameValues)
{
  if (m_currentMode == dp::BackgroundMode::Default || !m_enabled)
    return;

  // Render tiles relative to the screen center.
  frameValues.SetTo(m_programParams);
  auto const pivot = screen.GlobalRect().Center();
  math::Matrix<float, 4, 4> const mv = screen.GetModelView(pivot, 1.0f);
  m_programParams.m_modelView = glsl::make_mat4(mv.m_data);

  // Sort tiles by texture pointer to minimize texture switches.
  m_sortedTiles.clear();
  m_sortedTiles.reserve(m_tiles.size());
  for (auto const & [tileKey, binding] : m_tiles)
  {
    if (!screen.ClipRect().IsIntersect(tileKey.GetGlobalRect()))
      continue;
    auto imgIt = m_images.find(binding.m_imageUid);
    if (imgIt == m_images.end())
      continue;
    m_sortedTiles.push_back({tileKey, &imgIt->second, binding.m_rect});
  }
  if (m_sortedTiles.empty())
    return;

  std::sort(m_sortedTiles.begin(), m_sortedTiles.end(), [this](DrawEntry const & lhs, DrawEntry const & rhs)
  {
    bool const lhsCurrent = static_cast<int>(lhs.m_tileKey.m_zoomLevel) == m_lastCurrentZoomLevel;
    bool const rhsCurrent = static_cast<int>(rhs.m_tileKey.m_zoomLevel) == m_lastCurrentZoomLevel;
    if (lhsCurrent != rhsCurrent)
      return !lhsCurrent;
    auto const lhsTex = lhs.m_image->m_texturePool->GetTexture(lhs.m_image->m_textureId);
    auto const rhsTex = rhs.m_image->m_texturePool->GetTexture(rhs.m_image->m_textureId);
    if (lhsTex == rhsTex)
      return lhs.m_tileKey < rhs.m_tileKey;
    return lhsTex < rhsTex;
  });

  // Render tiles in batches with the same texture.
  uint32_t instanceIndex = 0;
  ref_ptr<dp::GpuProgram> prevProgram = nullptr;
  for (size_t i = 0; i < m_sortedTiles.size(); ++i)
  {
    auto const & entry = m_sortedTiles[i];
    auto const r = entry.m_tileKey.GetGlobalRect();
    auto const minR = (m2::PointD(r.minX(), r.minY()) - pivot);
    auto const maxR = (m2::PointD(r.maxX(), r.maxY()) - pivot);
    m_programParams.m_tileCoordsMinMax[instanceIndex] = glsl::vec4(
        static_cast<float>(minR.x), static_cast<float>(minR.y), static_cast<float>(maxR.x), static_cast<float>(maxR.y));
    m_programParams.m_textureRectMinMax[instanceIndex] =
        glsl::vec4(entry.m_rect.minX(), entry.m_rect.minY(), entry.m_rect.maxX(), entry.m_rect.maxY());
    m_programParams.m_textureIndex[instanceIndex] = static_cast<int>(entry.m_image->m_textureId);

    auto const tex = entry.m_image->m_texturePool->GetTexture(entry.m_image->m_textureId);
    // Flush the accumulated batch when it is full, this is the last tile, or the next tile uses a different texture.
    bool flushBatch = instanceIndex + 1 == gpu::kTileBackgroundMaxCount || i + 1 == m_sortedTiles.size();
    if (!flushBatch)
      flushBatch =
          tex != m_sortedTiles[i + 1].m_image->m_texturePool->GetTexture(m_sortedTiles[i + 1].m_image->m_textureId);
    if (flushBatch)
    {
      auto & state = entry.m_image->m_texturePool->IsHardwareTexture2dArrayUsed() ? m_stateArray : m_state;

      state.SetColorTexture(tex);

      auto program = mng->GetProgram(state.GetProgram<gpu::Program>());
      if (prevProgram != program)
      {
        context->SetCullingEnabled(false);
        program->Bind();
        prevProgram = program;
      }
      dp::ApplyState(context, program, state);
      mng->GetParamsSetter()->Apply(context, program, m_programParams);

      m_instancing->DrawInstancedTriangleStrip(context, instanceIndex + 1, 4);

      // Restart filling from the beginning
      instanceIndex = 0;
    }
    else
    {
      ++instanceIndex;
    }
  }

  if (prevProgram != nullptr)
  {
    prevProgram->Unbind();
    context->SetCullingEnabled(true);
  }
}

void TileBackgroundRenderer::ClearContextDependentResources(ref_ptr<dp::GraphicsContext> context)
{
  CHECK(context != nullptr, ());

  // Cancel awaiting tile background reading requests for the previous mode.
  for (auto const & tileKey : m_awaitingTiles)
    m_cancelTileBackgroundReadingFn(tileKey, m_currentMode);
  m_awaitingTiles.clear();

  // Release all images (referenced or not) for the previous mode.
  for (auto const & [uid, info] : m_images)
    info.m_texturePool->ReleaseTexture(context, info.m_textureId);
  m_images.clear();
  m_unreferencedLRU.clear();
  m_refreshTiles.clear();
  m_refreshingTiles.clear();
  m_tiles.clear();
}

void TileBackgroundRenderer::SetBackgroundMode(ref_ptr<dp::GraphicsContext> context, dp::BackgroundMode mode)
{
  if (m_currentMode == mode)
    return;

  m_currentMode = mode;

  if (context == nullptr)
    return;

  ClearContextDependentResources(context);

  if (m_currentMode != dp::BackgroundMode::Default)
    OnUpdateViewport(context, m_lastCoverage, m_lastCurrentZoomLevel);
}

void TileBackgroundRenderer::SetEnabled(ref_ptr<dp::GraphicsContext> context, bool enabled)
{
  if (m_enabled == enabled)
    return;
  m_enabled = enabled;
  if (context == nullptr)
    return;
  ClearContextDependentResources(context);
  if (m_enabled)
    OnUpdateViewport(context, m_lastViewportCoverage, m_lastViewportZoomLevel);
}

void TileBackgroundRenderer::RefreshTrafficTiles(ref_ptr<dp::GraphicsContext> context)
{
  if (m_currentMode != dp::BackgroundMode::Traffic || !m_enabled || context == nullptr)
    return;

  // Do not clear the last frame. Mark visible and padded tiles for replacement; each old tile is
  // swapped only after its updated image is ready, so panning and one-minute refreshes stay solid.
  m_refreshTiles.clear();
  m_refreshingTiles.clear();
  for (int x = m_lastCoverage.m_minTileX; x < m_lastCoverage.m_maxTileX; ++x)
    for (int y = m_lastCoverage.m_minTileY; y < m_lastCoverage.m_maxTileY; ++y)
      m_refreshTiles.emplace(x, y, static_cast<uint8_t>(m_lastCurrentZoomLevel));
  RetryTrafficTiles(context);
}

void TileBackgroundRenderer::RetryTrafficTiles(ref_ptr<dp::GraphicsContext> context)
{
  if (m_currentMode != dp::BackgroundMode::Traffic || !m_enabled || context == nullptr)
    return;
  OnUpdateViewport(context, m_lastViewportCoverage, m_lastViewportZoomLevel);
}

dp::BackgroundMode TileBackgroundRenderer::GetBackgroundMode() const
{
  return m_currentMode;
}

}  // namespace df
