// Generator of the querydata of the grids whose bounding box in another projection is not the
// bounding box of their corners:
//
//   202601011200_arctic.sqd    a polar stereographic grid of 20 x 20 points and 100 km cells with
//                              the North Pole in the middle, between the grid points
//   202601011200_bering.sqd    a polar stereographic grid of 20 x 20 points and 50 km cells from
//                              170E 60N across the antimeridian to 170W, the Bering Sea
//   202601011200_rotated.sqd   a rotated latlon grid of 29 x 21 points and 2.5 degree cells
//                              (south pole 0E 30S, rotated longitudes -30...40 and latitudes
//                              -25...25) from the Atlantic to Siberia. The east edge of the grid
//                              is a great circle from the Red Sea (39E 23N) to Siberia (92E 54N):
//                              in a polar stereographic projection of the central longitude 10E
//                              it is an arc which bulges 200 km to the east of both of its ends,
//                              the corners of the grid
//
// The value of a grid point is 100 * latitude + longitude of the point (-180...180), so that a
// grid placed wrongly by a reader or a writer shows up as values which do not match the
// coordinates. The data has one time, 2026-01-01 18:00 UTC.
//
//   c++ -std=c++17 -o make_querydata make_querydata.cpp -I/usr/include/smartmet \
//       -lsmartmet-newbase && ./make_querydata .
//
// (add the include and library directories of GDAL if they are not the default ones)

#include <newbase/NFmiFastQueryInfo.h>
#include <newbase/NFmiQueryData.h>
#include <newbase/NFmiQueryDataUtil.h>
#include <newbase/NFmiRotatedLatLonArea.h>
#include <newbase/NFmiStereographicArea.h>
#include <newbase/NFmiTimeList.h>

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace
{
void write(const NFmiArea &area, unsigned long nx, unsigned long ny, const std::string &filename)
{
  NFmiParamBag pbag;
  pbag.Add(NFmiDataIdent(NFmiParam(kFmiTemperature,
                                   "Temperature",
                                   kFloatMissing,
                                   kFloatMissing,
                                   kFloatMissing,
                                   kFloatMissing,
                                   "%.1f",
                                   kLinearly)));

  NFmiMetTime origintime(2026, 1, 1, 12, 0, 0);
  NFmiMetTime validtime(2026, 1, 1, 18, 0, 0);
  NFmiTimeList tlist;
  tlist.Add(new NFmiMetTime(validtime));

  NFmiGrid grid(&area, nx, ny);

  NFmiParamDescriptor pdesc(pbag);
  NFmiTimeDescriptor tdesc(origintime, tlist);
  NFmiHPlaceDescriptor hdesc(grid);
  NFmiVPlaceDescriptor vdesc;
  NFmiQueryInfo info(pdesc, tdesc, hdesc, vdesc);

  std::unique_ptr<NFmiQueryData> data(NFmiQueryDataUtil::CreateEmptyData(info));
  if (!data)
    throw std::runtime_error("Failed to create querydata for " + filename);

  NFmiFastQueryInfo qi(data.get());
  qi.First();
  for (qi.ResetLocation(); qi.NextLocation();)
  {
    const NFmiPoint latlon = qi.LatLon();
    double lon = latlon.X();
    if (lon > 180)
      lon -= 360;
    qi.FloatValue(static_cast<float>(100 * latlon.Y() + lon));
  }

  data->Write(filename);

  std::cout << filename << ": bottom left " << area.BottomLeftLatLon().X() << ","
            << area.BottomLeftLatLon().Y() << " top right " << area.TopRightLatLon().X() << ","
            << area.TopRightLatLon().Y() << '\n';
}
}  // namespace

int main(int argc, char *argv[])
{
  try
  {
    const std::string dir = (argc > 1 ? argv[1] : ".");

    // The corners are 950 km from the pole along both axes
    NFmiStereographicArea arctic(NFmiPoint(-45, 77.097731), NFmiPoint(135, 77.097731), 0);
    write(arctic, 20, 20, dir + "/202601011200_arctic.sqd");

    NFmiStereographicArea bering(NFmiPoint(170, 60), 950000, 950000, 180);
    write(bering, 20, 20, dir + "/202601011200_bering.sqd");

    NFmiRotatedLatLonArea rotated(NFmiPoint(-30, -25),
                                  NFmiPoint(40, 25),
                                  NFmiPoint(0, -30),
                                  NFmiPoint(0, 0),
                                  NFmiPoint(1, 1),
                                  true);
    write(rotated, 29, 21, dir + "/202601011200_rotated.sqd");
    return 0;
  }
  catch (const std::exception &e)
  {
    std::cerr << "Error: " << e.what() << '\n';
    return 1;
  }
}
