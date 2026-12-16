// ======================================================================
/*!
 * \brief SmartMet download service plugin; grib streaming
 */
// ======================================================================

#include "GribStreamer.h"
#include "Datum.h"
#include "GribTools.h"
#include "Query.h"
#include "Resources.h"
#include "Tools.h"
#include <boost/interprocess/sync/lock_options.hpp>
#include <gis/OGRSpatialReferenceFactory.h>
#include <gis/ProjInfo.h>
#include <gis/SpatialReference.h>
#include <grid-content/queryServer/definition/ParameterValues.h>
#include <grid-files/grid/Typedefs.h>
#include <macgyver/Cancellation.h>
#include <macgyver/Exception.h>
#include <newbase/NFmiArea.h>
#include <newbase/NFmiDataIdent.h>
#include <newbase/NFmiDataMatrix.h>
#include <newbase/NFmiGlobals.h>
#include <newbase/NFmiLevel.h>
#include <newbase/NFmiParam.h>
#include <newbase/NFmiPoint.h>
#include <newbase/NFmiSaveBaseFactory.h>
#include <newbase/NFmiString.h>
#include <spine/HTTP.h>
#include <spine/Parameter.h>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <list>
#include <memory>
#include <ogr_spatialref.h>
#include <optional>
#include <sstream>
#include <string>
#include <utility>

namespace SmartMet::QueryServer
{
class Query;
}  // namespace SmartMet::QueryServer

using namespace std;

using namespace boost::interprocess;

namespace {
  // "typeOfLevel": grib_ls -n vertical somegrib.grb2
  //
  // Note: eccodes has no level type named "groundOrWaterSurface"; the name of the ground or
  // water surface level (grib1 level type 1, grib2 fixed surface type 1) is "surface". Up to
  // eccodes 2.31 setting an unknown level type was silently ignored, with newer eccodes it fails.
  //
  const string GroundLevel("surface");
  const string PressureLevel("isobaricInhPa");
  const string HybridLevel("hybrid");
  const string EntireAtmosphere("entireAtmosphere");
  const string HeightLevel("heightAboveSea");
  const string HeightAboveGroundLevel("heightAboveGround");
  const string DepthLevel("depthBelowSea");
  const string NominalTopLevel("nominalTop");
  const string MeanSeaLevel("meanSea");
  const string MostUnstableParcelLevel("mostUnstableParcel");
  const string HeightLayerLevel("heightAboveGroundLayer");
  const string IsothermalLevel("isothermal");
  const string MaxWindLevel("maxWind");
}

namespace SmartMet
{
namespace Plugin
{
namespace Download
{
GribStreamer::GribStreamer(const Spine::HTTP::Request &req,
                           const Config &config,
                           const Query &query,
                           const Producer &producer,
                           const ReqParams &reqParams)
    : DataStreamer(req, config, query, producer, reqParams)
    , itsGrib1Flag(reqParams.outputFormat == Grib1)
{
  try
  {
    // Get grib handle

    grib_context *c = grib_context_get_default();
    itsGribHandle = grib_handle_new_from_samples(c, itsGrib1Flag ? "GRIB1" : "GRIB2");
    if (!itsGribHandle)
      throw Fmi::Exception(BCP,
                             string("Could not get handle for grib") + (itsGrib1Flag ? "1" : "2"));

    // Set tables version for grib2

    if (reqParams.grib2TablesVersion > 0)
      gset(itsGribHandle,
             "gribMasterTablesVersionNumber", (unsigned long)reqParams.grib2TablesVersion);
  }
  catch (...)
  {
    // The destructor does not run if the constructor throws

    if (itsGribHandle)
    {
      grib_handle_delete(itsGribHandle);
      itsGribHandle = nullptr;
    }

    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

GribStreamer::~GribStreamer()
{
  if (itsGribHandle)
    grib_handle_delete(itsGribHandle);
}

// ----------------------------------------------------------------------
/*!
 * \brief Determine grid x/y scanning directions
 */
// ----------------------------------------------------------------------

void GribStreamer::scanningDirections(long &iNegative, long &jPositive) const
{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wswitch-enum"
  try
  {
    // newbase enum includes all kinds of variations
    // which are useless here. Should use specific
    // enums for specific purposes
    //
    // ???
    //
    // Did not quite get the comment above in plugin's point of view, using the same enums as
    // newbase
    // ...
    //
    //		e.g. NFmiGridBase.cpp:
    //
    //		switch(itsStartingCorner)
    //		{
    //		case kBottomLeft:
    //		  return true;
    //		case kBottomRight:
    //		  {
    //		  }
    //		case kTopLeft:
    //		  {
    //		  }
    //		case kTopRight:
    //		  {
    //		  }
    //		default:
    //		  {
    //		  }
    //		}

    switch (itsGridOrigo)
    {
      case kTopLeft:
        iNegative = 0;
        jPositive = 0;
        break;

      case kTopRight:
        iNegative = 1;
        jPositive = 0;
        break;

      case kBottomLeft:
        iNegative = 0;
        jPositive = 1;
        break;

      case kBottomRight:
        iNegative = 1;
        jPositive = 1;
        break;

      default:
        throw Fmi::Exception(BCP, "Unknown grid scanning mode");
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
#pragma clang diagnostic pop
}

// ----------------------------------------------------------------------
/*!
 * \brief Set shape of the earth
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::setShapeOfTheEarth(const NFmiArea *area)
{
  try
  {
    string ellipsoid;
    double radiusOrSemiMajor = NAN;
    double invFlattening = NAN;

    OGRSpatialReference *geometrySRS = itsResources.getGeometrySRS();

    if ((!geometrySRS) && (!area))
      throw Fmi::Exception(BCP, "Internal error, either SRS or NFmiArea is required");

    const string WKT = (geometrySRS ? "" : area->WKT());

    extractSpheroidFromGeom(geometrySRS, WKT, ellipsoid, radiusOrSemiMajor, invFlattening);

    long resolAndCompFlags = get_long(itsGribHandle, "resolutionAndComponentFlags");

    if (itsGrib1Flag)
    {
      if (invFlattening > 0)
        resolAndCompFlags |= (1 << static_cast<int>(Datum::Grib1::Sphere::Wgs84));
      else
        resolAndCompFlags &= ~(1 << static_cast<int>(Datum::Grib1::Sphere::Wgs84));

      gset(itsGribHandle, "resolutionAndComponentFlags", resolAndCompFlags);
    }
    else
    {
      uint8_t shapeOfTheEarth = 0;

      if (ellipsoid == "WGS 84")
        shapeOfTheEarth = 5;  // WGS84
      else if (ellipsoid == "GRS 1980")
        shapeOfTheEarth = 4;  // IAG-GRS80
      else if ((fabs(invFlattening - 297) < 0.01) && (fabs(radiusOrSemiMajor - 6378160.0) < 0.01))
        shapeOfTheEarth = 2;  // IAU in 1965
      else if (invFlattening > 0)
        shapeOfTheEarth = 7;
      else if (fabs(radiusOrSemiMajor - 6367470.0) < 0.01)
        shapeOfTheEarth = 0;
      else if (fabs(radiusOrSemiMajor - 6371229.0) < 0.01)
        shapeOfTheEarth = 6;
      else
      {
        // Spherical with radius specified by data producer

        shapeOfTheEarth = 1;
      }

      gset(itsGribHandle, "shapeOfTheEarth", shapeOfTheEarth);

      if (shapeOfTheEarth == 1)
      {
        gset(itsGribHandle, "scaleFactorOfRadiusOfSphericalEarth", 0.0);
        gset(itsGribHandle, "scaledValueOfRadiusOfSphericalEarth", radiusOrSemiMajor);
      }
      else if (shapeOfTheEarth == 7)
      {
        double semiMinor = radiusOrSemiMajor - (radiusOrSemiMajor * (1 / invFlattening));

        gset(itsGribHandle, "scaleFactorOfMajorAxisOfOblateSpheroidEarth", 0.0);
        gset(itsGribHandle, "scaledValueOfMajorAxisOfOblateSpheroidEarth", radiusOrSemiMajor);
        gset(itsGribHandle, "scaleFactorOfMinorAxisOfOblateSpheroidEarth", 0.0);
        gset(itsGribHandle, "scaledValueOfMinorAxisOfOblateSpheroidEarth", semiMinor);
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set the increments of a grib latlon or rotated latlon grid
 *
 * GRIB1 stores the increments in millidegrees. An increment which is not
 * a multiple of a millidegree would be rounded, and the grid points
 * calculated with it would drift further from their true positions on every
 * row or column: by 5 kilometers in 150 rows. Such increments are marked as
 * not given. The grid points are then calculated from the first and the last
 * one, which is as accurate as the coordinates of GRIB1 are.
 */
// ----------------------------------------------------------------------

void GribStreamer::setLatlonIncrementsToGrib(double gridCellWidthInDegrees,
                                             double gridCellHeightInDegrees) const
{
  try
  {
    if (itsGrib1Flag)
    {
      // The accuracy of the coordinates of the first and the last grid point in degrees
      const double accuracy = 0.0005;

      // How far the last grid point would be from its true position with the rounded increment
      const auto drift = [](double increment, size_t count)
      { return (count - 1) * fabs(increment - (round(increment * 1000) / 1000)); };

      if ((drift(gridCellWidthInDegrees, itsNX) > accuracy) ||
          (drift(gridCellHeightInDegrees, itsNY) > accuracy))
      {
        gset(itsGribHandle, "ijDirectionIncrementGiven", 0L);
        gset_missing(itsGribHandle, "iDirectionIncrement");
        gset_missing(itsGribHandle, "jDirectionIncrement");

        return;
      }

      gset(itsGribHandle, "ijDirectionIncrementGiven", 1L);
    }

    gset(itsGribHandle, "iDirectionIncrementInDegrees", gridCellWidthInDegrees);
    gset(itsGribHandle, "jDirectionIncrementInDegrees", gridCellHeightInDegrees);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set grib latlon projection metadata
 */
// ----------------------------------------------------------------------

void GribStreamer::setLatlonGeometryToGrib() const
{
  try
  {
    gset(itsGribHandle, "typeOfGrid", "regular_ll");

    // BS-3150; adjust bbox longitudes for global grid data;
    //          grid-engine returns blLon 0 and trLon -0.1 e.g. for ECG
    //
    // Note:    grid data/grid is trusted to be returned nonflipped even though
    //          grid.original.reverseYDirection is 1; forcing jPositive to 1.
    //          Also swapping corner latitudes, see comment below

    auto blLon = itsBoundingBox.bottomLeft.X();
    auto trLon = itsBoundingBox.topRight.X();
    auto blLat = itsBoundingBox.bottomLeft.Y();
    auto trLat = itsBoundingBox.topRight.Y();
    auto trLon2 = trLon;
    bool gridContent = (itsReqParams.dataSource == GridContent);
    long iNegative = 0;
    long jPositive = 0;

    scanningDirections(iNegative, jPositive);

    if (gridContent)
    {
      if ((blLon < 0.0) && (fabs(blLon) < 1.0) && (trLon == 0.0))
      {
        // Global grid data

        trLon = trLon2 = 360 + blLon;
        blLon = 0;
      }
      else if ((trLon < 0) && (blLon > 0))
      {
        // e.g. bbox 175,-90,-175,90, x -axis span 10 degrees

        trLon2 = trLon + 360;
      }

      // Note: If y -axis is flipped, bbox latitudes were swapped earlier; swap them back ...
      //
      //   getGridQueryInfo():
      //
      //   auto BL = (((itsGridOrigo != kTopLeft) || itsCropping.crop) ? BOTTOMLEFT : TOPRIGHT);
      //   auto TR = (((itsGridOrigo != kTopLeft) || itsCropping.crop) ? TOPRIGHT : BOTTOMLEFT);
      //
      // Did not remove the initial swapping yet should it be needed in some cases i.e.
      // should grid-engine return the bbox swapped sometimes ? Then the swapping
      // might be needed ?
      //
      // So this swap should later be removed too if the initial bbox lat swapping is removed

      if ((itsGridOrigo == kTopLeft) && !itsCropping.crop)
      {
        trLat = blLat;
        blLat = itsBoundingBox.topRight.Y();
      }

      jPositive = (blLat < trLat);
    }

    if ((!itsCropping.cropped) && itsReqParams.gridStepXY && (itsReqGridSizeX > 1) &&
        (itsReqGridSizeY > 1))
    {
      // The last point of a stepped grid is the last stepped point, which is the last point
      // of the unstepped grid only if the step divides the number of grid cells

      const double xStep = (*(itsReqParams.gridStepXY))[0].first;
      const double yStep = (*(itsReqParams.gridStepXY))[0].second;
      const bool wrapped = (trLon2 != trLon);

      trLon2 = blLon + (((itsNX - 1) * xStep) * (trLon2 - blLon)) / (itsReqGridSizeX - 1);
      trLon = ((wrapped && (trLon2 > 180)) ? (trLon2 - 360) : trLon2);
      trLat = blLat + (((itsNY - 1) * yStep) * (trLat - blLat)) / (itsReqGridSizeY - 1);
    }

    gset(itsGribHandle, "longitudeOfFirstGridPointInDegrees", blLon);
    gset(itsGribHandle, "latitudeOfFirstGridPointInDegrees", blLat);
    gset(itsGribHandle, "longitudeOfLastGridPointInDegrees", trLon);
    gset(itsGribHandle, "latitudeOfLastGridPointInDegrees", trLat);

    gset(itsGribHandle, "Ni", itsNX);
    gset(itsGribHandle, "Nj", itsNY);

    double gridCellHeightInDegrees = fabs((trLat - blLat) / (itsNY - 1));
    double gridCellWidthInDegrees = fabs((trLon2 - blLon) / (itsNX - 1));

    gset(itsGribHandle, "jScansPositively", jPositive);
    gset(itsGribHandle, "iScansNegatively", iNegative);

    setLatlonIncrementsToGrib(gridCellWidthInDegrees, gridCellHeightInDegrees);

    // DUMP(itsGribHandle, "geography");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set grib rotated latlon projection metadata
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::setRotatedLatlonGeometryToGrib(const NFmiArea *area)
{
  try
  {
    BBoxCorners rotLLBBox;
    double slon = 0.0;
    double slat = 0.0;

    if (itsReqParams.dataSource == QueryData)
    {
      auto* geometrySRS = itsResources.getGeometrySRS();

      if ((!geometrySRS) && (!area))
        throw Fmi::Exception(BCP, "Internal error, either SRS or NFmiArea is required");

      auto srs = geometrySRS ? Fmi::SpatialReference(*geometrySRS) : area->SpatialReference();
      const auto& projInfo = srs.projInfo();

      auto opt_plat = projInfo.getDouble("o_lat_p");
      auto opt_plon = projInfo.getDouble("o_lon_p");

      if (*opt_plon != 0)
        throw Fmi::Exception(
            BCP, "GRIB does not support rotated latlon areas where longitude is also rotated");

      slon = *opt_plon;
      slat = -(*opt_plat);

      auto* rotEqcSRS = srs.get();
      char* p4Str = nullptr;
      rotEqcSRS->exportToProj4(&p4Str);
      string rotLLp4Str(boost::algorithm::replace_first_copy(string(p4Str), "eqc", "latlong"));
      CPLFree(p4Str);
      OGRSpatialReference rotLLSRS;
      rotLLSRS.importFromProj4(rotLLp4Str.c_str());
      rotLLSRS.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);

      OGRSpatialReference llSRS;
      llSRS.importFromProj4("+proj=latlong +datum=WGS84");
      llSRS.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);

      OGRCoordinateTransformation *ll2rotLLCT =
          itsResources.getCoordinateTransformation(&llSRS, &rotLLSRS);

      double lon[] = { itsBoundingBox.bottomLeft.X(), itsBoundingBox.topRight.X() };
      double lat[] = { itsBoundingBox.bottomLeft.Y(), itsBoundingBox.topRight.Y() };

      if (!(ll2rotLLCT->Transform(2, lon, lat)))
        throw Fmi::Exception(BCP, "Coordinate transformation failed");

      rotLLBBox = BBoxCorners{NFmiPoint(lon[0], lat[0]), NFmiPoint(lon[1], lat[1])};
    }
    else
    {
      // TODO: Negate slat ?

      slon = itsGridMetaData.southernPoleLon;
      slat = itsGridMetaData.southernPoleLat;

      rotLLBBox = *(itsGridMetaData.targetBBox);
    }

    if (slon)
      throw Fmi::Exception(
          BCP, "GRIB does not support rotated latlon areas where longitude is also rotated");

    if ((!itsCropping.cropped) && itsReqParams.gridStepXY && (itsReqGridSizeX > 1) &&
        (itsReqGridSizeY > 1))
    {
      // The last point of a stepped grid is the last stepped point, which is the last point
      // of the unstepped grid only if the step divides the number of grid cells

      const double xStep = (*(itsReqParams.gridStepXY))[0].first;
      const double yStep = (*(itsReqParams.gridStepXY))[0].second;
      const auto& bl = rotLLBBox.bottomLeft;
      const auto& tr = rotLLBBox.topRight;

      rotLLBBox.topRight =
          NFmiPoint(bl.X() + (((itsNX - 1) * xStep) * (tr.X() - bl.X())) / (itsReqGridSizeX - 1),
                    bl.Y() + (((itsNY - 1) * yStep) * (tr.Y() - bl.Y())) / (itsReqGridSizeY - 1));
    }

    gset(itsGribHandle, "typeOfGrid", "rotated_ll");

    gset(itsGribHandle, "latitudeOfSouthernPoleInDegrees", slat);

    gset(itsGribHandle, "longitudeOfFirstGridPointInDegrees", rotLLBBox.bottomLeft.X());
    gset(itsGribHandle, "latitudeOfFirstGridPointInDegrees", rotLLBBox.bottomLeft.Y());
    gset(itsGribHandle, "longitudeOfLastGridPointInDegrees", rotLLBBox.topRight.X());
    gset(itsGribHandle, "latitudeOfLastGridPointInDegrees", rotLLBBox.topRight.Y());

    gset(itsGribHandle, "Ni", itsNX);
    gset(itsGribHandle, "Nj", itsNY);

    double gridCellHeightInDegrees =
        fabs((rotLLBBox.topRight.Y() - rotLLBBox.bottomLeft.Y()) / (itsNY - 1));
    double gridCellWidthInDegrees =
        fabs((rotLLBBox.topRight.X() - rotLLBBox.bottomLeft.X()) / (itsNX - 1));

    long iNegative = 0;
    long jPositive = 0;

    scanningDirections(iNegative, jPositive);

    gset(itsGribHandle, "jScansPositively", jPositive);
    gset(itsGribHandle, "iScansNegatively", iNegative);

    setLatlonIncrementsToGrib(gridCellWidthInDegrees, gridCellHeightInDegrees);

    // DUMP(itsGribHandle, "geography");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set grib stereographic projection metadata
 *
 * Defaults obtained by a DUMP call once the projection is set:
 *
 * Nx = 16
 * Ny = 31
 * latitudeOfFirstGridPointInDegrees = 60
 * longitudeOfFirstGridPointInDegrees = 0
 * LaDInDegrees = 0
 * orientationOfTheGridInDegrees = 0
 * DxInMetres = 2000
 * DyInMetres = 2000
 * iScansNegatively = 0
 * jScansPositively = 0
 * jPointsAreConsecutive = 0
 * gridType = "polar_stereographic"
 * bitmapPresent = 0
 *
 * HOWEVER: GRIB1 has a fixed true latitude of 60 degrees, at least if you
 * look at /usr/share/grib_api/definitions/grib1/grid_definition_5.def
 */
// ----------------------------------------------------------------------

void GribStreamer::setStereographicGeometryToGrib(const NFmiArea *area) const
{
  try
  {
    OGRSpatialReference *geometrySRS = itsResources.getGeometrySRS();

    if ((!geometrySRS) && (!area))
      throw Fmi::Exception(BCP, "Internal error, either SRS or NFmiArea is required");

    gset(itsGribHandle, "typeOfGrid", "polar_stereographic");

    // Note: grib2 longitude 0-360

    double lon = itsBoundingBox.bottomLeft.X();
    double lon_0 = NAN;
    double lat_0 = NAN;
    double lat_ts = NAN;

    if ((!itsGrib1Flag) && (lon < 0))
      lon += 360;

    gset(itsGribHandle, "longitudeOfFirstGridPointInDegrees", lon);
    gset(itsGribHandle, "latitudeOfFirstGridPointInDegrees", itsBoundingBox.bottomLeft.Y());

    gset(itsGribHandle, "Ni", itsNX);
    gset(itsGribHandle, "Nj", itsNY);

    gset(itsGribHandle, "DxInMetres", fabs(itsDX));
    gset(itsGribHandle, "DyInMetres", fabs(itsDY));

    if (!geometrySRS)
    {
      auto projInfo = area->SpatialReference().projInfo();

      auto opt_lon_0 = projInfo.getDouble("lon_0");
      auto opt_lat_0 = projInfo.getDouble("lat_0");
      auto opt_lat_ts = projInfo.getDouble("lat_ts");
      lon_0 = (opt_lon_0 ? *opt_lon_0 : 0);
      lat_0 = (opt_lat_0 ? *opt_lat_0 : 90);
      lat_ts = (opt_lat_ts ? *opt_lat_ts : 90);
    }
    else
    {
      lon_0 = getProjParam(*geometrySRS, SRS_PP_CENTRAL_MERIDIAN);
      lat_ts = getProjParam(*geometrySRS, SRS_PP_LATITUDE_OF_ORIGIN);
      lat_0 = (lat_ts > 0) ? 90 : -90;
    }

    if ((!itsGrib1Flag) && (lon_0 < 0))
      lon_0 += 360;

    gset(itsGribHandle, "orientationOfTheGridInDegrees", lon_0);

    long iNegative = 0;
    long jPositive = 0;

    scanningDirections(iNegative, jPositive);

    gset(itsGribHandle, "jScansPositively", jPositive);
    gset(itsGribHandle, "iScansNegatively", iNegative);

    if (!itsGrib1Flag)
      gset(itsGribHandle, "LaDInDegrees", lat_ts);
    else if (lat_ts != 60)
      throw Fmi::Exception(
          BCP,
          "GRIB1 true latitude can only be 60 for polar stereographic projections with grib_api "
          "library");

    if (lat_0 != 90 && lat_0 != -90)
      throw Fmi::Exception(BCP, "GRIB format supports only polar stereographic projections");

    if (lat_0 != 90)
      throw Fmi::Exception(BCP, "Only N-pole polar stereographic projections are supported");

    // DUMP(itsGribHandle,"geography");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set grib mercator projection metadata
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::setMercatorGeometryToGrib() const
{
  try
  {
    gset(itsGribHandle, "typeOfGrid", "mercator");

    // Note: grib2 longitude 0-360

    double lon = itsBoundingBox.bottomLeft.X();

    if ((!itsGrib1Flag) && (lon < 0))
      lon += 360;

    gset(itsGribHandle, "longitudeOfFirstGridPointInDegrees", lon);
    gset(itsGribHandle, "latitudeOfFirstGridPointInDegrees", itsBoundingBox.bottomLeft.Y());

    lon = itsBoundingBox.topRight.X();

    if ((!itsGrib1Flag) && (lon < 0))
      lon += 360;

    gset(itsGribHandle, "longitudeOfLastGridPointInDegrees", lon);
    gset(itsGribHandle, "latitudeOfLastGridPointInDegrees", itsBoundingBox.topRight.Y());

    gset(itsGribHandle, "Ni", itsNX);
    gset(itsGribHandle, "Nj", itsNY);

    gset(itsGribHandle, "DiInMetres", fabs(itsDX));
    gset(itsGribHandle, "DjInMetres", fabs(itsDY));

    long iNegative = 0;
    long jPositive = 0;

    scanningDirections(iNegative, jPositive);

    gset(itsGribHandle, "jScansPositively", jPositive);
    gset(itsGribHandle, "iScansNegatively", iNegative);

    double lon_0 = 0;
    double lat_ts = 0;

    OGRSpatialReference *geometrySRS = itsResources.getGeometrySRS();

    if (geometrySRS)
    {
      lon_0 = getProjParam(*geometrySRS, SRS_PP_CENTRAL_MERIDIAN);

      if ((!itsGrib1Flag) && (lon_0 < 0))
        lon_0 += 360;

      if (EQUAL(itsGridMetaData.projection.c_str(), SRS_PT_MERCATOR_2SP))
      {
        lat_ts = getProjParam(*geometrySRS, SRS_PP_STANDARD_PARALLEL_1);
      }
    }

    gset(itsGribHandle, "orientationOfTheGridInDegrees", lon_0);
    gset(itsGribHandle, "LaDInDegrees", lat_ts);

    // DUMP(itsGribHandle,"geography");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set grib lambert conformal projection metadata
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::setLambertConformalGeometryToGrib(const NFmiArea *area) const
{
  try
  {
    OGRSpatialReference *geometrySRS = itsResources.getGeometrySRS();
    OGRSpatialReference areaSRS;

    if ((!geometrySRS) && (!area))
      throw Fmi::Exception(BCP, "Internal error, either SRS or NFmiArea is required");

    if (!geometrySRS)
    {
      // Copy from the cached factory instead of re-parsing the WKT (proj.db lookup).
      areaSRS = *Fmi::OGRSpatialReferenceFactory::Create(area->WKT());
      geometrySRS = &areaSRS;
    }

    gset(itsGribHandle, "typeOfGrid", "lambert");

    // Note: grib2 longitude 0-360

    double lon = itsBoundingBox.bottomLeft.X();

    if ((!itsGrib1Flag) && (lon < 0))
      lon += 360;

    gset(itsGribHandle, "longitudeOfFirstGridPointInDegrees", lon);
    gset(itsGribHandle, "latitudeOfFirstGridPointInDegrees", itsBoundingBox.bottomLeft.Y());

    gset(itsGribHandle, "Nx", itsNX);
    gset(itsGribHandle, "Ny", itsNY);

    gset(itsGribHandle, "DxInMetres", fabs(itsDX));
    gset(itsGribHandle, "DyInMetres", fabs(itsDY));

    long iNegative = 0;
    long jPositive = 0;

    scanningDirections(iNegative, jPositive);

    gset(itsGribHandle, "jScansPositively", jPositive);
    gset(itsGribHandle, "iScansNegatively", iNegative);

    double southPoleLon = 0;
    double southPoleLat = -90;

    gset(itsGribHandle, "longitudeOfSouthernPoleInDegrees", southPoleLon);
    gset(itsGribHandle, "latitudeOfSouthernPoleInDegrees", southPoleLat);

    double lat_ts = getProjParam(*geometrySRS, SRS_PP_LATITUDE_OF_ORIGIN);
    double lon_0 = getProjParam(*geometrySRS, SRS_PP_CENTRAL_MERIDIAN);

    const auto* projection = geometrySRS->GetAttrValue("PROJECTION");
    if (!projection)
      throw Fmi::Exception(BCP, "Geometry PROJECTION not set");

    double latin1 = getProjParam(*geometrySRS, SRS_PP_STANDARD_PARALLEL_1);
    double latin2 = NAN;

    if (EQUAL(projection, SRS_PT_LAMBERT_CONFORMAL_CONIC_2SP))
      latin2 = getProjParam(*geometrySRS, SRS_PP_STANDARD_PARALLEL_2);
    else
      latin2 = latin1;

    gset(itsGribHandle, "Latin1InDegrees", latin1);
    gset(itsGribHandle, "Latin2InDegrees", latin2);

    // Error with grib1 if setting LaDInDegrees (meps: to latin1) at least if projection
    // truly is SP1 (latin2 == latin1)

    if ((!itsGrib1Flag) && (lon_0 < 0))
      lon_0 += 360;

    if (!itsGrib1Flag)
      gset(itsGribHandle, "LaDInDegrees", ((latin2 == latin1) ? latin1 : lat_ts));

    gset(itsGribHandle, "LoVInDegrees", lon_0);

    // DUMP(itsGribHandle,"geography");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set grib lambert equal area projection metadata
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::setLambertAzimuthalEqualAreaGeometryToGrib() const
{
  try
  {
    if (itsGrib1Flag)
      throw Fmi::Exception(BCP, "LAEA is not supported in grib1 format");

    OGRSpatialReference *geometrySRS = itsResources.getGeometrySRS();

    if (!geometrySRS)
      throw Fmi::Exception(BCP, "SRS is not set");

    gset(itsGribHandle, "typeOfGrid", "lambert_azimuthal_equal_area");

    // Note: grib2 longitude 0-360

    double lon = itsBoundingBox.bottomLeft.X();

    if ((!itsGrib1Flag) && (lon < 0))
      lon += 360;

    gset(itsGribHandle, "longitudeOfFirstGridPointInDegrees", lon);
    gset(itsGribHandle, "latitudeOfFirstGridPointInDegrees", itsBoundingBox.bottomLeft.Y());

    gset(itsGribHandle, "Nx", itsNX);
    gset(itsGribHandle, "Ny", itsNY);

    gset(itsGribHandle, "DxInMetres", fabs(itsDX));
    gset(itsGribHandle, "DyInMetres", fabs(itsDY));

    long iNegative = 0;
    long jPositive = 0;

    scanningDirections(iNegative, jPositive);

    gset(itsGribHandle, "jScansPositively", jPositive);
    gset(itsGribHandle, "iScansNegatively", iNegative);

    double lat_ts = getProjParam(*geometrySRS, SRS_PP_LATITUDE_OF_ORIGIN);
    double lon_0 = getProjParam(*geometrySRS, SRS_PP_LONGITUDE_OF_CENTER);

    if ((!itsGrib1Flag) && (lon_0 < 0))
      lon_0 += 360;

    gset(itsGribHandle, "standardParallelInDegrees", lat_ts);
    gset(itsGribHandle, "centralLongitudeInDegrees", lon_0);

    DUMP(itsGribHandle, "geography");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set grib named configuration settings.
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::setNamedSettingsToGrib() const
{
  try
  {
    string producer;

    if (itsReqParams.dataSource == GridContent)
    {
      // Take producer name from radon parameter name T-K:MEPS:1093:6,...

      vector<string> paramParts;
      itsQuery.parseRadonParameterName(itsParamIterator->name(), paramParts);
      producer = paramParts[1];
    }
    else
      producer = itsReqParams.producer;

    const Producer &pr = itsCfg.getProducer(producer);
    auto setBeg = pr.namedSettingsBegin();
    auto setEnd = pr.namedSettingsEnd();
    const char *const centre = "centre";
    bool hasCentre = false;

    for (auto it = setBeg; (it != setEnd); it++)
    {
      gset(itsGribHandle, (it->first).c_str(), it->second);

      if (it->first == centre)
        hasCentre = true;
    }

    // Use default procuder's centre by default

    if (!hasCentre)
    {
      const Producer &dpr = itsCfg.defaultProducer();
      const auto dit = dpr.namedSettings.find(centre);

      if (dit != dpr.namedSettingsEnd())
        gset(itsGribHandle, (dit->first).c_str(), dit->second);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set grib projection metadata
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::setGeometryToGrib(const NFmiArea *area, bool relative_uv)
{
  try
  {
    int classId = (itsReqParams.areaClassId != A_Native)
        ? (int) itsReqParams.areaClassId
        : area->ClassId();

    itsValueArray.resize(itsNX * itsNY);

    switch (classId)
    {
      case kNFmiLatLonArea:
        setLatlonGeometryToGrib();
        break;
      case kNFmiRotatedLatLonArea:
        setRotatedLatlonGeometryToGrib(area);
        break;
      case kNFmiStereographicArea:
        setStereographicGeometryToGrib(area);
        break;
      case kNFmiMercatorArea:
        setMercatorGeometryToGrib();
        break;
      case kNFmiLambertConformalConicArea:
        setLambertConformalGeometryToGrib(area);
        break;
      case kNFmiEquiDistArea:
        throw Fmi::Exception(BCP, "Equidistant projection is not supported by GRIB");
      case kNFmiGnomonicArea:
        throw Fmi::Exception(BCP, "Gnomonic projection is not supported by GRIB");
      case kNFmiPKJArea:
        throw Fmi::Exception(BCP, "PKJ projection is not supported by GRIB");
      case kNFmiYKJArea:
        throw Fmi::Exception(BCP, "YKJ projection is not supported by GRIB");
      case kNFmiKKJArea:
        throw Fmi::Exception(BCP, "KKJ projection is not supported by GRIB");
      default:
        throw Fmi::Exception(BCP, "Unsupported projection in input data");
    }

    // Set shape of the earth

    setShapeOfTheEarth(area);

    // Set wind component relativeness

    long resolAndCompFlags = get_long(itsGribHandle, "resolutionAndComponentFlags");

    if (relative_uv)
      resolAndCompFlags |= (1 << 3);
    else
      resolAndCompFlags &= ~(1 << 3);

    gset(itsGribHandle, "resolutionAndComponentFlags", resolAndCompFlags);

    // Bitmap to flag missing values

    gset(itsGribHandle, "bitmapPresent", 1);
    gset(itsGribHandle, "missingValue", gribMissingValue);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set grid grib projection metadata
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::setGridGeometryToGrib(const QueryServer::Query& /*gridQuery*/)
{
  try
  {
    itsValueArray.resize(itsNX * itsNY);

    switch (itsGridMetaData.projType)
    {
      case T::GridProjectionValue::LatLon:
        setLatlonGeometryToGrib();
        break;
      case T::GridProjectionValue::RotatedLatLon:
        setRotatedLatlonGeometryToGrib();
        break;
      case T::GridProjectionValue::PolarStereographic:
        setStereographicGeometryToGrib();
        break;
      case T::GridProjectionValue::Mercator:
        setMercatorGeometryToGrib();
        break;
      case T::GridProjectionValue::LambertConformal:
        setLambertConformalGeometryToGrib();
        break;
      case T::GridProjectionValue::LambertAzimuthalEqualArea:
        setLambertAzimuthalEqualAreaGeometryToGrib();
        break;
      default:
        throw Fmi::Exception(BCP, "Unsupported projection in input data");
    }

    // Set shape of the earth

    setShapeOfTheEarth();

    // Set wind component relativeness

    long resolAndCompFlags = get_long(itsGribHandle, "resolutionAndComponentFlags");

    if (itsGridMetaData.relativeUV)
      resolAndCompFlags |= (1 << 3);
    else
      resolAndCompFlags &= ~(1 << 3);

    gset(itsGribHandle, "resolutionAndComponentFlags", resolAndCompFlags);

    // Bitmap to flag missing values

    gset(itsGribHandle, "bitmapPresent", 1);
    gset(itsGribHandle, "missingValue", gribMissingValue);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get grib level type for the less common level types
 */
// ----------------------------------------------------------------------

string GribStreamer::gribOtherLevelType(bool gridContent, FmiLevelType levelType, int &level) const
{
  if (isMostUnstableParcelLevel(levelType, gridContent))
  {
    level = 0;
    return MostUnstableParcelLevel;
  }
  else if (isMaxThetaELevel(levelType, gridContent))
  {
    return HeightAboveGroundLevel;
  }
  else if (isHeightLayerLevel(levelType, gridContent))
  {
    return HeightAboveGroundLevel;
  }
  else if (isIsothermalLevel(levelType, gridContent))
  {
    // Level value is the temperature in 1/100 K; passed through as the scaled value
    return IsothermalLevel;
  }
  else if (isMaxWindLevel(levelType, gridContent))
  {
    return HeightAboveGroundLevel;
  }

  throw Fmi::Exception(
      BCP, "Unrecognized level type " + boost::lexical_cast<string>(levelType));
}

// ----------------------------------------------------------------------
/*!
 * \brief Set grib level and parameter. Parameter's index in config
 * 		table is returned in 'paramIdx'
 *
 */
// ----------------------------------------------------------------------

string GribStreamer::gribLevelTypeAndLevel(bool gridContent, FmiLevelType levelType,
                                           NFmiLevel *cfgLevel, int &level) const
{
  if (gridContent)
  {
    if (isGroundLevel(levelType))
      return GroundLevel;
    if (isEntireAtmosphereLevel(levelType))
      return EntireAtmosphere;
  }
  else
  {
    if (isSurfaceLevel(levelType))
    {
      if (cfgLevel)
      {
        level = boost::numeric_cast<int>(cfgLevel->LevelValue());
        return string(cfgLevel->GetName());
      }

      level = 0;
      return EntireAtmosphere;
    }
  }

  if (isPressureLevel(levelType, gridContent))
  {
    if (gridContent)
    {
      // Grid pressure levels are Pa, output level is hPa

      level /= 100;
    }

    return PressureLevel;
  }
  if (isHybridLevel(levelType, gridContent))
    return HybridLevel;
  if (isHeightLevel(levelType, level, gridContent))
    return HeightLevel;
  if (isDepthLevel(levelType, level, gridContent))
    return DepthLevel;
  if (isNominalTopLevel(levelType, gridContent))
  {
    level = 0;
    return NominalTopLevel;
  }
  if (isMeanSeaLevel(levelType, gridContent))
  {
    if (level == 0)
      return MeanSeaLevel;

    return HeightLevel;
  }
  return gribOtherLevelType(gridContent, levelType, level);
}

namespace
{
// Find the parameter configuration index for querydata parameter. Preferring entry with level
// for surface data and without level for pressure and hybrid data. If preferred entry does not
// exist, taking the first entry for the parameter. Returns the table size if there is no entry.
std::size_t findParamConfig(const ParamChangeTable &pTable,
                            signed long usedParId,
                            FmiLevelType levelType)
{
  std::size_t j = pTable.size();

  for (std::size_t i = 0; i < pTable.size(); ++i)
  {
    if (usedParId != pTable[i].itsWantedParam.GetIdent())
      continue;

    const NFmiLevel *cfgLevel = pTable[i].itsLevel;

    if ((isSurfaceLevel(levelType) && cfgLevel) || (!(isSurfaceLevel(levelType) || cfgLevel)))
      return i;

    if (j == pTable.size())
      j = i;
  }

  return j;
}

// Find the parameter configuration index for radon parameter. Preferring entry for the
// producer, otherwise taking the first entry without producer. Returns the table size if there
// is no entry.
std::size_t findRadonParamConfig(const ParamChangeTable &pTable,
                                 bool grib1,
                                 const std::string &radonParam,
                                 const std::string &radonProducer)
{
  std::size_t j = pTable.size();

  for (std::size_t i = 0; i < pTable.size(); ++i)
  {
    if (pTable[i].itsRadonName != radonParam)
      continue;

    if (!((grib1 && pTable[i].itsGrib1Param) || ((!grib1) && pTable[i].itsGrib2Param)))
      continue;

    if (pTable[i].itsRadonProducer == radonProducer)
      return i;

    if ((j == pTable.size()) && pTable[i].itsRadonProducer.empty())
      j = i;
  }

  return j;
}

// Set grib2 product definition template number and ensemble perturbation number.
//
// Since productDefinitionTemplateNumber is currently not available in radon (to dump
// into plugin's grib parameter configuration), if template number is not set in configuration,
// using templateNumber 0 (NormalProduct) for deterministic forecast data and 1
// (EnsembleForecast) for ensemble forecasts when storing data fetched with radon names. The
// logic does not work for all parameters though; the correct template number must be set to
// configuration when needed.
void setGrib2TemplateNumber(grib_handle *gribHandle,
                            bool gridContent,
                            T::ForecastType forecastType,
                            T::ForecastNumber forecastNumber,
                            std::optional<long> templateNumber)
{
  bool ensemble = isEnsembleForecast(forecastType);

  if (gridContent && (!templateNumber))
    templateNumber = (ensemble ? 1 : 0);

  if (templateNumber && (gridContent || (*templateNumber != 0)))
    gset(gribHandle, "productDefinitionTemplateNumber", *templateNumber);

  if (ensemble)
    gset(gribHandle, "perturbationNumber", forecastNumber);
}

// Set the parameter identification into grib buffer
void setGribParameter(grib_handle *gribHandle,
                      bool grib1,
                      const ParamChangeItem *config,
                      signed long usedParId)
{
  const GribParamId *gribParam = nullptr;
  if (config)
    gribParam = (grib1 ? &config->itsGrib1Param : &config->itsGrib2Param);

  if (!gribParam || !(*gribParam))
  {
    gset(gribHandle, "paramId", usedParId);
    return;
  }

  if (grib1)
  {
    if ((*gribParam)->itsTable2Version)
      gset(gribHandle, "table2Version", *((*gribParam)->itsTable2Version));

    gset(gribHandle, "indicatorOfParameter", *((*gribParam)->itsParamNumber));
  }
  else
  {
    gset(gribHandle, "discipline", *((*gribParam)->itsDiscipline));
    gset(gribHandle, "parameterCategory", *((*gribParam)->itsCategory));
    gset(gribHandle, "parameterNumber", *((*gribParam)->itsParamNumber));
  }
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Store the parameter configuration index of radon parameter and producer
 */
// ----------------------------------------------------------------------

void GribStreamer::cacheParamConfigIndex(const string &radonParam,
                                         const string &radonProducer,
                                         std::size_t paramIdx)
{
  auto paramIndexIter = paramConfigIndexes.find(radonParam);

  if (paramIndexIter == paramConfigIndexes.end())
    paramIndexIter =
        paramConfigIndexes.insert(make_pair(radonParam, ParamConfigProducerIndexes())).first;

  paramIndexIter->second.insert(make_pair(radonProducer, paramIdx));
}

void GribStreamer::setLevelAndParameterToGrib(int level,
                                              const NFmiParam &theParam,
                                              const string &paramName,
                                              const ParamChangeTable &pTable,
                                              std::size_t &paramIdx)
{
  // Get parameter id, and configured level type and value for surface data.
  //
  // Using hardcoded level types for pressure, hybrid and height/depth data and for
  // surface data if level configuration is missing.

  try
  {
    string centre;
    string levelTypeStr;
    string radonProducer;
    string radonParam;
    signed long usedParId = theParam.GetIdent();
    NFmiLevel *cfgLevel = nullptr;
    FmiLevelType levelType = itsLevelType;
    T::ForecastType forecastType = 0;
    T::ForecastNumber forecastNumber = 0;
    std::optional<long> templateNumber;
    bool gridContent = (itsReqParams.dataSource == GridContent);
    bool foundParam = false;

    paramIdx = pTable.size();

    if (gridContent)
    {
      // Take parameter name and level type from radon parameter name T-K:MEPS:1093:6,...

      vector<string> paramParts;
      itsQuery.parseRadonParameterName(paramName, paramParts);
      radonParam = paramParts[0];
      radonProducer = paramParts[1];

      levelType = FmiLevelType(getParamLevelId(paramName, paramParts));
      forecastType = getForecastType(paramName, paramParts);
      forecastNumber = getForecastNumber(paramName, paramParts);

      // Search map for the param and producer and return the parameter config index
      // if found and the radon parameter does not change (looping timesteps).
      //
      // TODO: Use parameter config index map for querydata and gridmapping queries too ?

      auto paramIndexIter = paramConfigIndexes.find(radonParam);

      if (paramIndexIter != paramConfigIndexes.end())
      {
        auto it = paramIndexIter->second.find(radonProducer);
        foundParam = (it != paramIndexIter->second.end());

        if (foundParam)
        {
          paramIdx = it->second;

          if (paramName == itsPreviousParam)
            return;
        }
      }

      itsPreviousParam = paramName;
    }

    std::size_t i = paramIdx;

    if (!foundParam)
    {
      i = (gridContent ? findRadonParamConfig(pTable, itsGrib1Flag, radonParam, radonProducer)
                       : findParamConfig(pTable, usedParId, levelType));

      if (gridContent && (i >= pTable.size()))
        throw Fmi::Exception(BCP, "No grib configuration for parameter " + radonParam);
    }

    paramIdx = i;

    if (i < pTable.size())
    {
      if (! gridContent)
        cfgLevel = pTable[i].itsLevel;
      else if (!foundParam)
        cacheParamConfigIndex(radonParam, radonProducer, paramIdx);

      usedParId = pTable[i].itsOriginalParamId;
      centre = pTable[i].itsCentre;
      templateNumber = pTable[i].itsTemplateNumber;
    }

    levelTypeStr = gribLevelTypeAndLevel(gridContent, levelType, cfgLevel, level);

    if (!centre.empty())
      gset(itsGribHandle, "centre", centre);

    // Reset the step left by the previous message before the product definition template is
    // changed; step type, template number and paramId can all change it. If the forecast time
    // is stored in minutes, eccodes 2.48 fails to change the template when the time is whole
    // hours and eccodes 2.31 when it is not. eccodes 2.48 does not even report the failure,
    // the data would be stored with the template and step of an instantaneous parameter.

    gset(itsGribHandle, "stepUnits", "h");
    gset(itsGribHandle, "startStep", 0L);
    gset(itsGribHandle, "endStep", 0L);

    // Cannot set template number 0 unless stepType has been set
    //
    // Note: Comment above is weird because templateNumber is tested to be nonzero ?

    gset(itsGribHandle, "stepType", "instant");

    if (!itsGrib1Flag)
      setGrib2TemplateNumber(
          itsGribHandle, gridContent, forecastType, forecastNumber, templateNumber);

    setGribParameter(
        itsGribHandle, itsGrib1Flag, ((i < pTable.size()) ? &pTable[i] : nullptr), usedParId);

    gset(itsGribHandle, "typeOfLevel", levelTypeStr);
    gset(itsGribHandle, "level", boost::numeric_cast<long>(abs(level)));
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

namespace
{
// Get the configured grib1 indicatorOfTimeRange or grib2 typeOfStatisticalProcessing.
// Returns true if the step type is set.
bool getGribStepType(const ParamChangeItem &config,
                     bool grib1,
                     std::optional<long> &indicatorOfTimeRange,
                     std::optional<long> &typeOfStatisticalProcessing)
{
  if (grib1)
  {
    if (config.itsGrib1Param)
      indicatorOfTimeRange = config.itsGrib1Param->itsIndicatorOfTimeRange;

    return (static_cast<bool>(indicatorOfTimeRange));
  }
  if (config.itsGrib2Param)
  {
    typeOfStatisticalProcessing = config.itsGrib2Param->itsTypeOfStatisticalProcessing;
    return (static_cast<bool>(typeOfStatisticalProcessing));
  }
  return false;
}

// Set the start and end step of a sub daily aggregate
void setSubDailyAggregateSteps(const Fmi::DateTime &validTime,
                               long periodLengthMinutes,
                               long step,
                               long dataTimeStep,
                               bool endTimeStamped,
                               long &startStep,
                               long &endStep)
{
  Fmi::TimeDuration td(validTime.time_of_day());
  long validTimeMinutes = (td.hours() * 60) + td.minutes();
  long periodStartMinutes = (validTimeMinutes / periodLengthMinutes) * periodLengthMinutes;

  if (endTimeStamped)
  {
    // Use validtime as end step
    //
    if (periodStartMinutes == validTimeMinutes)
    {
      // Set start step backwards to the start of ending/full aggregate period
      //
      startStep = step - periodLengthMinutes;
    }
    else
    {
      // Set start step backwards to the start of current/incomplete aggregate period
      //
      startStep = step - (validTimeMinutes - periodStartMinutes);
    }
  }
  else
  {
    // Set start step to the start of current/incomplete aggregate period and advance end
    // step
    //
    startStep = step - (validTimeMinutes - periodStartMinutes);
    endStep += dataTimeStep;
  }
}

// Get the aggregate period of daily and monthly data.
//
// Note: For daily and monthly data aggregate period length (if given/nonzero) must equal
// time step; we do not support cumulative aggregates
void getDailyAggregatePeriod(const Fmi::DateTime &validTime,
                             long timeStep,
                             bool endTimeStamped,
                             Fmi::DateTime &periodStart,
                             Fmi::DateTime &periodEnd)
{
  Fmi::DateTime validTimeDate = validTime.date();

  if (endTimeStamped)
  {
    if (timeStep == DataStreamer::minutesInDay)
    {
      // Previous day
      //
      periodStart = Fmi::DateTime((validTimeDate - Fmi::TimeDuration(1, 0, 0)).date());
      periodEnd = validTimeDate;
    }
    else
    {
      // Previous month
      //
      Fmi::Date d((validTimeDate - Fmi::TimeDuration(1, 0, 0)).date());
      periodStart = Fmi::DateTime(Fmi::Date(d.year(), d.month(), 1));
      periodEnd = Fmi::DateTime(Fmi::Date(
          validTimeDate.date().year(), validTimeDate.date().month(), 1));
    }
  }
  else
  {
    if (timeStep == DataStreamer::minutesInDay)
    {
      // Current day
      //
      periodStart = validTimeDate;
      periodEnd = Fmi::DateTime((periodStart + Fmi::TimeDuration(25, 0, 0)).date());
    }
    else
    {
      // Current month
      //
      periodStart = Fmi::DateTime(Fmi::Date(
          validTimeDate.date().year(), validTimeDate.date().month(), 1));
      Fmi::DateTime t(periodStart + Fmi::TimeDuration(32 * 24, 0, 0));
      periodEnd = Fmi::DateTime(Fmi::Date(t.date().year(), t.date().month(), 1));
    }
  }
}

// Check that the aggregate period length is the same or multiple of data time step for
// time steps less than day
void checkAggregatePeriodLength(long periodLengthMinutes, long dataTimeStep, long timeStep)
{
  if (((dataTimeStep < DataStreamer::minutesInDay) && (periodLengthMinutes % dataTimeStep)) ||
      ((timeStep >= DataStreamer::minutesInDay) && (periodLengthMinutes != timeStep)) ||
      (timeStep > DataStreamer::minutesInMonth))
    throw Fmi::Exception(BCP,
                         "Aggregate period length " +
                             boost::lexical_cast<string>(periodLengthMinutes) +
                             " min is not valid for data time step " +
                             boost::lexical_cast<string>(timeStep) + " min");
}

// Set the step type, or the configured indicatorOfTimeRange or typeOfStatisticalProcessing
// into grib buffer
void setGribStepType(grib_handle *gribHandle,
                     bool grib1,
                     const std::string &stepType,
                     const std::optional<long> &indicatorOfTimeRange,
                     const std::optional<long> &typeOfStatisticalProcessing)
{
  if (stepType.empty())
  {
    if (grib1)
      gset(gribHandle, "indicatorOfTimeRange", indicatorOfTimeRange.value());
    else
      gset(gribHandle, "typeOfStatisticalProcessing", typeOfStatisticalProcessing.value());
  }
  else
    gset(gribHandle, "stepType", stepType);
}

// Set the date and time of the origintime into grib buffer
void setGribDateAndTime(grib_handle *gribHandle, const Fmi::DateTime &originTime)
{
  Fmi::Date d = originTime.date();
  Fmi::TimeDuration t = originTime.time_of_day();

  long dateLong = d.year() * 10000 + d.month() * 100 + d.day();
  long timeLong = t.hours() * 100 + t.minutes();

  gset(gribHandle, "date", dateLong);
  gset(gribHandle, "time", timeLong);
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Set step data into grib buffer
 */
// ----------------------------------------------------------------------

void GribStreamer::setStepToGrib(const ParamChangeTable &pTable,
                                 std::size_t paramIdx,
                                 bool setOriginTime,
                                 const Fmi::DateTime &validTime)
{
  try
  {
    // The steps are calculated in minutes

    string stepType;
    Fmi::TimeDuration fromOriginTime(validTime - itsGribOriginTime);
    long step = (fromOriginTime.hours() * 60) + fromOriginTime.minutes();
    long startStep = step;
    long endStep = step;

    // Set step type and calculate start and end step for aggregates.
    //
    // Note: There's no metadata available about whether given data/parameter has start or end time
    // stamping; stamping is selected with boolean 'bDataIsEndTimeStamped'.
    //
    // Even though the existence of parameter configuration block having format specific entry is
    // tested also when querying with radon names (when source=grid), the configuration
    // has been searched earlier and format specific configuration exists for the parameter.
    // Aggregate period length is currently not available as such in radon; it may have been
    // embedded in some parameter names but that is not checked. Period length will not be set if
    // it has not been manually set to configuration.

    const bool bDataIsEndTimeStamped = true;
    bool hasParamConfig = (paramIdx < pTable.size());
    bool hasStepType = (hasParamConfig && (!pTable[paramIdx].itsStepType.empty()));
    std::optional<long> indicatorOfTimeRange;
    std::optional<long> typeOfStatisticalProcessing;

    if (hasParamConfig && (!hasStepType))
      hasStepType = getGribStepType(
          pTable[paramIdx], itsGrib1Flag, indicatorOfTimeRange, typeOfStatisticalProcessing);

    if (hasStepType)
    {
      // Aggregate period length must be the same or multiple of data time step for time steps less
      // than day
      //
      long timeStep = ((itsReqParams.timeStep > 0) ? itsReqParams.timeStep : itsDataTimeStep);

      if (timeStep <= 0)
        throw Fmi::Exception(BCP,
                               "Invalid data timestep " + boost::lexical_cast<string>(timeStep) +
                                   " for producer '" + itsReqParams.producer + "'");

      if (pTable[paramIdx].itsPeriodLengthMinutes > 0)
      {
        checkAggregatePeriodLength(
            pTable[paramIdx].itsPeriodLengthMinutes, itsDataTimeStep, timeStep);

        if (timeStep < minutesInDay)
          setSubDailyAggregateSteps(validTime,
                                    pTable[paramIdx].itsPeriodLengthMinutes,
                                    step,
                                    itsDataTimeStep,
                                    bDataIsEndTimeStamped,
                                    startStep,
                                    endStep);
      }

      if (timeStep >= minutesInDay)
      {
        Fmi::DateTime periodStart;
        Fmi::DateTime periodEnd;
        getDailyAggregatePeriod(validTime, timeStep, bDataIsEndTimeStamped, periodStart, periodEnd);

        startStep = (periodStart - itsGribOriginTime).hours() * 60;
        endStep = (periodEnd - itsGribOriginTime).hours() * 60;
      }

      if (startStep < 0)
      {
        // Can't be negative, set start step to 0 and adjust origintime and end step accordingly
        //
        itsGribOriginTime -= Fmi::TimeDuration(0, -startStep, 0);
        endStep -= startStep;
        startStep = 0;

        setOriginTime = true;
      }

      setGribStepType(itsGribHandle,
                      itsGrib1Flag,
                      pTable[paramIdx].itsStepType,
                      indicatorOfTimeRange,
                      typeOfStatisticalProcessing);
    }

    if (setOriginTime)
      setGribDateAndTime(itsGribHandle, itsGribOriginTime);

    // Set time step and unit.
    //
    // The steps are stored in hours until a step which is not whole hours is met, and in minutes
    // from there on. This is what eccodes 2.31 did when the steps were always set in minutes;
    // eccodes 2.48 stores the steps in the unit they are set in. Selecting the unit here gives
    // the same grib regardless of the eccodes version.

    const long minutesInHour = 60;

    if ((startStep % minutesInHour != 0) || (endStep % minutesInHour != 0))
      itsMinuteSteps = true;

    gset(itsGribHandle, "stepUnits", itsMinuteSteps ? "m" : "h");
    gset(itsGribHandle, "startStep", itsMinuteSteps ? startStep : (startStep / minutesInHour));
    gset(itsGribHandle, "endStep", itsMinuteSteps ? endStep : (endStep / minutesInHour));
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Return time adjusted backwards to even timestep
 *
 */
// ----------------------------------------------------------------------

namespace
{
Fmi::DateTime adjustToTimeStep(const Fmi::DateTime &pt, long timeStepInMinutes)
{
  try
  {
    if (timeStepInMinutes <= 0)
      throw Fmi::Exception(BCP,
                             "adjustToTimeStep: Invalid data timestep " +
                                 boost::lexical_cast<string>(timeStepInMinutes));

    if ((timeStepInMinutes == 60) || (timeStepInMinutes == 180) || (timeStepInMinutes == 360) ||
        (timeStepInMinutes == 720))
      return Fmi::DateTime(pt.date(),
                   Fmi::TimeDuration(pt.time_of_day().hours() -
                                     (pt.time_of_day().hours() % (timeStepInMinutes / 60)),
                                 0,
                                 0));
    if (timeStepInMinutes == DataStreamer::minutesInDay)
      return Fmi::DateTime(pt.date(), Fmi::TimeDuration(0, 0, 0));
    if (timeStepInMinutes == DataStreamer::minutesInMonth)
      return Fmi::DateTime(Fmi::Date(pt.date().year(), pt.date().month(), 1),
                           Fmi::TimeDuration(0, 0, 0));

    return pt;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// Output value of a grid value, possibly scaled
double gribValue(float value, bool scaled, float scale, float offset, double missingValue)
{
  if (value == ParamValueMissing)
    return missingValue;
  if (!scaled)
    return value;
  return (value + offset) / scale;
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Copy data (one level/param/time grid) into grib buffer
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::addValuesToGrib(const Engine::Querydata::Q& q,
                                   const NFmiMetTime &vTime,
                                   int level,
                                   const NFmiDataMatrix<float> &dataValues,
                                   float scale,
                                   float offset)
{
  try
  {
    // Set named configuration settings

    setNamedSettingsToGrib();

    // Use first validtime as origintime if it is earlier than the origintime.
    //
    // Note: originTime is unset (is_not_a_date_time()) when called for first time instant.
    //
    //		 If the actual data origintime is used, adjust it backwards to even data timestep;
    //		 the output validtimes are set as number of timesteps forwards from the origintime.

    Fmi::DateTime oTime = q->originTime();
    Fmi::DateTime validTime = vTime;
    bool setOriginTime = (itsOriginTime.is_not_a_date_time() || (itsOriginTime != oTime));

    if (setOriginTime)
    {
      // Set origintime
      //
      itsOriginTime = oTime;
      itsGribOriginTime =
          ((validTime < itsOriginTime) ? validTime
                                       : adjustToTimeStep(itsOriginTime, itsDataTimeStep));
    }

    // Set level and parameter. Parameter's index in 'ptable' is returned in paramIdx (needed in
    // setStep())

    NFmiParam param(*(q->param().GetParam()));
    const ParamChangeTable &pTable = itsCfg.getParamChangeTable();
    std::size_t paramIdx = pTable.size();

    setLevelAndParameterToGrib(level, param, "", pTable, paramIdx);

    // Set start and end step and step type (for average, cumulative etc. data)

    setStepToGrib(pTable, paramIdx, setOriginTime, validTime);

    // Load the data, cropping the grid/values it if manual cropping is set

    bool cropxy = (itsCropping.cropped && itsCropping.cropMan);
    std::size_t x0 = (cropxy ? itsCropping.bottomLeftX : 0);
    std::size_t y0 = (cropxy ? itsCropping.bottomLeftY : 0);
    std::size_t xN = (itsCropping.cropped ? (x0 + itsCropping.gridSizeX) : itsReqGridSizeX);
    std::size_t yN = (itsCropping.cropped ? (y0 + itsCropping.gridSizeY) : itsReqGridSizeY);

    std::size_t xStep = (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].first : 1);
    std::size_t yStep = (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].second : 1);
    std::size_t x = 0;
    std::size_t y = 0;
    int i = 0;

    for (y = y0; (y < yN); y += yStep)
      for (x = x0; (x < xN); x += xStep, i++)
      {
        float value = dataValues[x][y];

        if (value != kFloatMissing)
          itsValueArray[i] = (value + offset) / scale;
        else
          itsValueArray[i] = gribMissingValue;
      }

    setValuesToGrib();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set values (itsValueArray) to grib with requested packing
 *
 * Setting bitsPerValue does not repack the values already set to the
 * handle, and setting packingType to its current value does nothing.
 * If bitsPerValue was changed after setting the values, the message would
 * have the new bitsPerValue with data packed using the old one, resulting
 * either to "Data section size mismatch" error or silently wrong values
 * when decoding. Since eccodes uses bitsPerValue 0 for constant fields,
 * this would happen not only for the first message but also for each
 * message following a constant field (and for constant fields themselves).
 *
 * Packing type and bitsPerValue are not set before the values, since then
 * the first message gets grid_simple packing when grid_second_order is
 * requested (BRAINSTORM-3378; eccodes 2.27.1 - 2.48.0).
 * Instead, if packing type or bitsPerValue differ from the requested ones
 * after setting the values, they are changed and the values are set again.
 * Note that eccodes itself switches to grid_simple packing and bitsPerValue 0
 * for constant fields; that is not changed here.
 */
// ----------------------------------------------------------------------

void GribStreamer::setValuesToGrib()
{
  try
  {
    grib_set_double_array(itsGribHandle, "values", itsValueArray.data(), itsValueArray.size());

    bool changed = false;

    if (itsReqParams.bitsPerValue >= 0 &&
        get_long(itsGribHandle, "bitsPerValue") != itsReqParams.bitsPerValue)
    {
      gset(itsGribHandle, "bitsPerValue", itsReqParams.bitsPerValue);
      changed = true;
    }

    if (!itsReqParams.packing.empty())
    {
      char packingType[100] = "";
      std::size_t len = sizeof(packingType);

      if (grib_get_string(itsGribHandle, "packingType", packingType, &len) != 0 ||
          itsReqParams.packing != packingType)
      {
        gset(itsGribHandle, "packingType", itsReqParams.packing);
        changed = true;
      }
    }

    if (changed)
      grib_set_double_array(itsGribHandle, "values", itsValueArray.data(), itsValueArray.size());
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Copy grid data (one level/param/time grid) into grib buffer
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::addGridValuesToGrib(const QueryServer::Query &gridQuery,
                                       const NFmiMetTime &vTime,
                                       int level,
                                       float scale,
                                       float offset)
{
  try
  {
    // Set named configuration settings

    setNamedSettingsToGrib();

    // Use first validtime as origintime if it is earlier than the origintime.
    //
    // Note: originTime is unset (is_not_a_date_time()) when called for first time instant.
    //
    //		 If the actual data origintime is used, adjust it backwards to even data timestep;
    //		 the output validtimes are set as number of timesteps forwards from the origintime.
    //
    // For function parameters analysistime is available only if set in the request since the
    // parameters can have multiple producers and their latest origintime may not be the same
    // and/or the function may return data originating from multiple generations, or if the
    // query includes data parameters too in which case latest valid origintime is selected from
    // content records prior the data query.
    //
    // Grid -engine could (should ?) return analysistime if there's only one function
    // parameter or all parameters have the same producer, and the input data originates from
    // single generation

    Fmi::DateTime oTime = itsGridMetaData.gridOriginTime;
    Fmi::DateTime validTime = vTime;

    if (oTime.is_not_a_date_time())
      // Query has function parameter(s) only, use each validtime as origintime too
      //
      oTime = vTime;

    bool setOriginTime = (itsOriginTime.is_not_a_date_time() || (itsOriginTime != oTime));

    if (setOriginTime)
    {
      // Set origintime
      //
      itsOriginTime = oTime;
      itsGribOriginTime =
          ((validTime < itsOriginTime) ? validTime
                                       : adjustToTimeStep(itsOriginTime, itsDataTimeStep));
    }

    // Set level and parameter. Parameter's index in 'ptable' is returned in paramIdx (needed in
    // setStep())

    NFmiParam param(itsParamIterator->number());
    const ParamChangeTable &pTable = itsCfg.getParamChangeTable();
    std::size_t paramIdx = pTable.size();

    setLevelAndParameterToGrib(level, param, itsParamIterator->name(), pTable, paramIdx);

    // Set start and end step and step type (for average, cumulative etc. data)

    setStepToGrib(pTable, paramIdx, setOriginTime, validTime);

    // Load the data, cropping the grid/values it if manual cropping is set

    bool cropxy = (itsCropping.cropped && itsCropping.cropMan);
    std::size_t x0 = (cropxy ? itsCropping.bottomLeftX : 0);
    std::size_t y0 = (cropxy ? itsCropping.bottomLeftY : 0);
    std::size_t xN = (itsCropping.cropped ? (x0 + itsCropping.gridSizeX) : itsReqGridSizeX);
    std::size_t yN = (itsCropping.cropped ? (y0 + itsCropping.gridSizeY) : itsReqGridSizeY);

    std::size_t xStep = (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].first : 1);
    std::size_t yStep = (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].second : 1);
    std::size_t x = 0;
    std::size_t y = 0;
    int i = 0;

    auto* const vVec = &(getValueListItem(gridQuery)->mValueVector);

    // No scaling applied to grid content data

    bool scaled = (itsReqParams.dataSource != GridContent);

    for (y = y0; (y < yN); y += yStep)
    {
      int j = y * xN;

      for (x = x0; (x < xN); x += xStep, j += xStep, i++)
        itsValueArray[i] = gribValue((*vVec)[j], scaled, scale, offset, gribMissingValue);
    }

    setValuesToGrib();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Add given data values and return complete grib message
 */
// ----------------------------------------------------------------------

string GribStreamer::getGribMessage(const Engine::Querydata::Q& q,
                                    int level,
                                    const NFmiMetTime &mt,
                                    const NFmiDataMatrix<float> &values,
                                    float scale,
                                    float offset)
{
  try
  {
    addValuesToGrib(q, mt, level, values, scale, offset);

    const void* mesg = nullptr;
    std::size_t mesg_len = 0;
    grib_get_message(itsGribHandle, &mesg, &mesg_len);

    if (mesg_len == 0)
      throw Fmi::Exception(BCP, "Empty grib message returned");

    return string((const char *)mesg, mesg_len);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Add given grid data values and return complete grib message
 */
// ----------------------------------------------------------------------

string GribStreamer::getGridGribMessage(const QueryServer::Query &gridQuery,
                                        int level,
                                        const NFmiMetTime &mt,
                                        float scale,
                                        float offset)
{
  try
  {
    addGridValuesToGrib(gridQuery, mt, level, scale, offset);

    const void* mesg = nullptr;
    std::size_t mesg_len = 0;
    grib_get_message(itsGribHandle, &mesg, &mesg_len);

    if (mesg_len == 0)
      throw Fmi::Exception(BCP, "Empty grib message returned");

    return string((const char *)mesg, mesg_len);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get next chunk of data. Called from SmartMet server code
 *
 */
// ----------------------------------------------------------------------

std::string GribStreamer::getChunk()
{
  try
  {
    try
    {
      ostringstream chunkBuf;
      string chunk;
      std::size_t chunkBufLength = 0;
      std::size_t nChunks = 0;

      while (!itsDoneFlag)
      {
        Fmi::check_cancelled();

        // Get next chunk e.g. next param/level/validtime grid
        //
        extractData(chunk);
        nChunks++;

        if (chunk.empty())
          itsDoneFlag = true;
        else
          chunkBufLength += chunk.length();

        // To avoid small chunk transfer overhead collect chunks until max chunk length or max count
        // of collected chunks is reached

        if (itsDoneFlag || (nChunks >= itsMaxMsgChunks) || (chunkBufLength >= itsChunkLength))
        {
          if (itsDoneFlag)
            setStatus(ContentStreamer::StreamerStatus::EXIT_OK);

          if (nChunks > 1)
          {
            chunkBuf << chunk;
            return chunkBuf.str();
          }

          return chunk;
        }

        chunkBuf << chunk;
      }

      return chunk;
    }
    catch (...)
    {
      setStatus(ContentStreamer::StreamerStatus::EXIT_ERROR);
      itsDoneFlag = true;

      // The server ends a cancelled response
      Fmi::rethrow_if_cancelled();

      Fmi::Exception exception(BCP, "Request processing exception!", nullptr);
      exception.addParameter("URI", itsURI);

      std::cerr << exception.getStackTrace();
    }

    return "";
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Load chunk of data; called by DataStreamer to get format specific chunk.
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::getDataChunk(Engine::Querydata::Q q,
                                const NFmiArea *area,
                                NFmiGrid * /* grid */,
                                int level,
                                const NFmiMetTime &mt,
                                NFmiDataMatrix<float> &values,
                                string &chunk)
{
  try
  {
    if (itsMetaFlag)
    {
      // Set geometry
      //
      setGeometryToGrib(area, q->isRelativeUV());
      itsMetaFlag = false;
    }

    // Build and get grib message

    chunk =
        getGribMessage(q, level, mt, values, itsScalingIterator->first, itsScalingIterator->second);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Load chunk of grid data; called by DataStreamer to get format specific chunk.
 *
 */
// ----------------------------------------------------------------------

void GribStreamer::getGridDataChunk(const QueryServer::Query &gridQuery,
                                    int level,
                                    const NFmiMetTime &mt,
                                    string &chunk)
{
  try
  {
    if (itsMetaFlag)
    {
      // Set geometry
      //
      setGridGeometryToGrib(gridQuery);
      itsMetaFlag = (itsReqParams.dataSource == GridMapping);
    }

    // Build and get grib message

    chunk = getGridGribMessage(
        gridQuery, level, mt, itsScalingIterator->first, itsScalingIterator->second);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

}  // namespace Download
}  // namespace Plugin
}  // namespace SmartMet
