// ======================================================================
/*!
 * \brief The longitude-latitude envelope of grid data
 */
// ======================================================================

#include "GridEnvelope.h"
#include <grid-files/common/Coordinate.h>
#include <grid-files/common/Point.h>
#include <grid-files/grib2/GridDefinition.h>
#include <grid-files/grid/Typedefs.h>
#include <macgyver/Cancellation.h>
#include <newbase/NFmiArea.h>
#include <newbase/NFmiPoint.h>
#include <newbase/NFmiRect.h>
#include <newbase/NFmiSaveBaseFactory.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace SmartMet
{
namespace Plugin
{
namespace Download
{
namespace
{
// The grid points of the edges of a grid, around the grid from its first point

std::vector<T::Point> edgePoints(int nx, int ny)
{
  std::vector<T::Point> points;
  points.reserve(2 * (static_cast<std::size_t>(nx) + ny));
  for (int i = 0; i < nx - 1; i++)
    points.emplace_back(i, 0);
  for (int j = 0; j < ny - 1; j++)
    points.emplace_back(nx - 1, j);
  for (int i = nx - 1; i > 0; i--)
    points.emplace_back(i, ny - 1);
  for (int j = ny - 1; j > 0; j--)
    points.emplace_back(0, j);
  return points;
}

// Is the pole of the given latitude inside the grid? A pole on an edge of the grid is not.

bool poleInGrid(const GRIB2::GridDefinition& grid, double latitude)
{
  try
  {
    double i = 0;
    double j = 0;
    return grid.getGridPointByLatLonCoordinatesNoCache(latitude, 0, i, j) && i > 0 && j > 0 &&
           i < grid.getGridColumnCount() - 1 && j < grid.getGridRowCount() - 1;
  }
  catch (...)
  {
    // The pole cannot be expressed in the projection of the grid
    Fmi::rethrow_if_cancelled();
    return false;
  }
}

// The envelope of the edges of a grid. The edges of a projected or a rotated grid reach beyond
// its corners: for example the northern edge of a polar stereographic or a Lambert conformal
// grid is closest to the pole in the middle, and the grid may contain the pole.

std::optional<LonLatEnvelope> edgeEnvelope(const GRIB2::GridDefinition& grid)
{
  try
  {
    const auto nx = grid.getGridColumnCount();
    const auto ny = grid.getGridRowCount();

    if (grid.getGridProjection() == T::GridProjectionValue::LatLon || nx < 2 || ny < 2)
      return {};

    auto points = edgePoints(static_cast<int>(nx), static_cast<int>(ny));
    T::Coordinate_vec coordinates;
    std::vector<bool> found;
    grid.getGridLatLonCoordinatesByGridPointList(points, coordinates, found);
    if (coordinates.size() != points.size() ||
        std::find(found.begin(), found.end(), false) != found.end())
      return {};

    // The longitudes are followed from point to point around the grid, without the jump of the
    // longitude at the antimeridian

    LonLatEnvelope e;
    e.west = e.east = coordinates.front().x();
    e.south = e.north = coordinates.front().y();
    double circles = 0;  // the full circles added to the longitudes
    for (std::size_t n = 1; n < coordinates.size(); n++)
    {
      const double change = coordinates[n].x() - coordinates[n - 1].x();
      circles -= 360 * std::round(change / 360);
      const double longitude = coordinates[n].x() + circles;
      e.west = std::min(e.west, longitude);
      e.east = std::max(e.east, longitude);
      e.south = std::min(e.south, coordinates[n].y());
      e.north = std::max(e.north, coordinates[n].y());
    }

    const double cycle = 360 * std::floor((e.west + 180) / 360);
    e.west -= cycle;
    e.east -= cycle;

    // All the longitudes meet at a pole in the grid

    const bool north = poleInGrid(grid, 90);
    const bool south = poleInGrid(grid, -90);
    if (north || south)
    {
      e.west = -180;
      e.east = 180;
      if (north)
        e.north = 90;
      if (south)
        e.south = -90;
    }

    return e;
  }
  catch (...)
  {
    Fmi::rethrow_if_cancelled();
    return {};
  }
}

// The envelopes by the geometries of the grids. An envelope takes the coordinates of all the
// points of the edges, and the same grids are asked for again and again.

std::mutex envelopeMutex;
std::map<std::string, std::optional<LonLatEnvelope>> envelopes;
const std::size_t maxEnvelopes = 10000;

}  // namespace

std::optional<LonLatEnvelope> gridEnvelope(const GRIB2::GridDefinition& grid)
{
  // The geometry tells everything the coordinates of the grid points are counted from
  const auto geometry = grid.getGridGeometryString();
  if (geometry.empty())
    return edgeEnvelope(grid);

  {
    std::lock_guard<std::mutex> lock(envelopeMutex);
    const auto pos = envelopes.find(geometry);
    if (pos != envelopes.end())
      return pos->second;
  }

  const auto envelope = edgeEnvelope(grid);

  std::lock_guard<std::mutex> lock(envelopeMutex);
  if (envelopes.size() >= maxEnvelopes)
    envelopes.clear();
  envelopes.emplace(geometry, envelope);
  return envelope;
}

// A pole on an edge of the area is not inside it: all the points of the top or the bottom edge
// of a latlon area may be at a pole.

bool poleInArea(const NFmiArea& area, double latitude)
{
  if (area.ClassId() == kNFmiLatLonArea)
    return false;

  const NFmiPoint xy = area.ToXY(NFmiPoint(0, latitude));
  if (!std::isfinite(xy.X()) || !std::isfinite(xy.Y()))
    return false;

  const NFmiRect& rect = area.XYArea();
  if (xy.X() <= std::min(rect.Left(), rect.Right()) ||
      xy.X() >= std::max(rect.Left(), rect.Right()) ||
      xy.Y() <= std::min(rect.Top(), rect.Bottom()) ||
      xy.Y() >= std::max(rect.Top(), rect.Bottom()))
    return false;

  // A projection which cannot express the pole may still give coordinates for it: the pole is
  // in the area only if the coordinates are those of the pole
  const NFmiPoint latlon = area.ToLatLon(xy);
  return (std::abs(latlon.Y() - latitude) < 0.001);
}

}  // namespace Download
}  // namespace Plugin
}  // namespace SmartMet
