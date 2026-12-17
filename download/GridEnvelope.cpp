// ======================================================================
/*!
 * \brief The longitude-latitude envelope of grid data
 */
// ======================================================================

#include "GridEnvelope.h"
#include <grid-files/grib2/GridDefinition.h>
#include <grid-files/grib2/GridEnvelope.h>
#include <grid-files/grid/Typedefs.h>
#include <newbase/NFmiArea.h>
#include <newbase/NFmiPoint.h>
#include <newbase/NFmiRect.h>
#include <newbase/NFmiSaveBaseFactory.h>
#include <algorithm>
#include <cmath>

namespace SmartMet
{
namespace Plugin
{
namespace Download
{
std::optional<LonLatEnvelope> gridEnvelope(const GRIB2::GridDefinition& grid)
{
  // The envelope of a latlon grid is spanned by its corners
  if (grid.getGridProjection() == T::GridProjectionValue::LatLon)
    return {};

  LonLatEnvelope e;
  if (!GRIB2::getGridLatLonEnvelope(grid, e.west, e.south, e.east, e.north))
    return {};
  return e;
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
