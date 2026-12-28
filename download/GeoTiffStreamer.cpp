// ======================================================================
/*!
 * \brief SmartMet download service plugin; GeoTIFF streaming
 */
// ======================================================================

#include "GeoTiffStreamer.h"
#include "Datum.h"
#include "Query.h"
#include "Resources.h"
#include "Tools.h"
#include <fmt/format.h>
#include <gis/CoordinateMatrix.h>
#include <gis/GdalRegister.h>
#include <gis/SpatialReference.h>
#include <grid-content/queryServer/definition/ParameterValues.h>
#include <grid-content/queryServer/definition/Query.h>
#include <grid-content/queryServer/definition/QueryParameter.h>
#include <grid-files/common/Coordinate.h>
#include <grid-files/grid/Typedefs.h>
#include <macgyver/Cancellation.h>
#include <macgyver/Exception.h>
#include <macgyver/StringConversion.h>
#include <newbase/NFmiArea.h>
#include <newbase/NFmiDataMatrix.h>
#include <newbase/NFmiGrid.h>
#include <newbase/NFmiMetTime.h>
#include <newbase/NFmiPoint.h>
#include <newbase/NFmiSaveBaseFactory.h>
#include <spine/HTTP.h>
#include <spine/Parameter.h>
#include <spine/Thread.h>
#include <atomic>
#include <cmath>
#include <cpl_error.h>
#include <gdal_priv.h>
#include <iostream>
#include <list>
#include <memory>
#include <unistd.h>
#include <utility>

namespace
{
// GDAL driver registration and GTiff file creation are not guaranteed thread safe
SmartMet::Spine::MutexType myGdalMutex;

// A unique name for each streamer. The thread is not enough, a streamer may be created while an
// earlier one from the same thread is still sending its file.
std::string temporaryFileName(const std::string& theDirectory)
{
  static std::atomic<unsigned long> counter{0};
  return fmt::format("{}/dls_{}_{}.tif", theDirectory, getpid(), ++counter);
}
}  // namespace

using namespace std;

namespace SmartMet
{
namespace Plugin
{
namespace Download
{
GeoTiffStreamer::GeoTiffStreamer(const Spine::HTTP::Request& req,
                                 const Config& config,
                                 const Query& query,
                                 const Producer& producer,
                                 const ReqParams& reqParams)
    : DataStreamer(req, config, query, producer, reqParams),
      itsFilename(temporaryFileName(config.getTempDirectory()))
{
}

GeoTiffStreamer::~GeoTiffStreamer()
{
  if (itsStream.is_open())
    itsStream.close();

  unlink(itsFilename.c_str());
}

namespace
{
// Read the next chunk of the file, or an empty string at the end of the file
std::string readFileChunk(std::ifstream &stream, unsigned int chunkLength)
{
  std::string chunk;
  if (!stream.eof())
  {
    std::unique_ptr<char[]> mesg(new char[chunkLength]);

    stream.read(mesg.get(), chunkLength);
    std::streamsize mesg_len = stream.gcount();

    if (mesg_len > 0)
      chunk = std::string(mesg.get(), mesg_len);
  }
  return chunk;
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Load all the data into the output file and open it for streaming
 */
// ----------------------------------------------------------------------

void GeoTiffStreamer::loadFile()
{
  string chunk;

  // Collect all slices into raster bands. 'chunk' serves only as 'end of data' indicator;
  // the actual values are read from 'itsGridValues' (querydata) or the grid query result.

  for (bool more = true; more; more = !itsLoadedFlag)
  {
    Fmi::check_cancelled();

    extractData(chunk);

    if (chunk.empty())
      itsLoadedFlag = true;
    else
      storeBand();
  }

  if (itsBands.empty())
    throw Fmi::Exception(BCP, "No data to write to GeoTIFF");

  writeFile();

  itsStream.open(itsFilename, ifstream::in | ifstream::binary);

  if (!itsStream)
    throw Fmi::Exception(BCP, "Unable to open file stream");
}

// ----------------------------------------------------------------------
/*!
 * \brief Get next chunk of data. Called from SmartMet server code
 *
 *    The data is first collected into raster bands (one per slice). When
 *    extraction is complete the multi-band GeoTIFF is written to a temp
 *    file which is then streamed in chunks.
 */
// ----------------------------------------------------------------------

std::string GeoTiffStreamer::getChunk()
{
  try
  {
    try
    {
      string chunk;

      if (!itsDoneFlag)
      {
        if (!itsLoadedFlag)
          loadFile();

        chunk = readFileChunk(itsStream, itsChunkLength);

        if (chunk.empty())
          itsDoneFlag = true;
      }

      if (itsDoneFlag)
        setStatus(ContentStreamer::StreamerStatus::EXIT_OK);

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
 * \brief Capture target grid geometry (geotransform and projection) from
 *        the first querydata slice.
 */
// ----------------------------------------------------------------------

void GeoTiffStreamer::captureGeometry(const Engine::Querydata::Q& q,
                                      const NFmiArea* area,
                                      const NFmiGrid* grid)
{
  try
  {
    itsWidth = itsNX;
    itsHeight = itsNY;

    if ((itsWidth < 1) || (itsHeight < 1))
      throw Fmi::Exception(BCP, "Invalid output grid size for GeoTIFF");

    // Corner cell-center coordinates in the target spatial reference. For latlon output the
    // "world" coordinates are lon/lat degrees, otherwise projected metres.

    const auto corners = querydataCorners(q, area, grid);
    const NFmiPoint& p0 = corners.first;
    const double stepX = corners.stepX;
    const double stepY = corners.stepY;

    double pixelW = (stepX != 0) ? std::fabs(stepX) : 1.0;
    double pixelH = (stepY != 0) ? std::fabs(stepY) : 1.0;

    // GeoTIFF is north-up: row 0 is the northernmost row. Newbase grids normally run south to
    // north (stepY > 0), so the rows are flipped when storing band values.

    itsFlipY = (stepY >= 0);

    double yTop = (stepY >= 0) ? (p0.Y() + (itsHeight - 1) * std::fabs(stepY)) : p0.Y();
    double xLeft = (stepX >= 0) ? p0.X() : (p0.X() - (itsWidth - 1) * std::fabs(stepX));

    itsGeoTransform[0] = xLeft - pixelW / 2;  // x of top-left corner of top-left pixel
    itsGeoTransform[1] = pixelW;              // pixel width
    itsGeoTransform[2] = 0;
    itsGeoTransform[3] = yTop + pixelH / 2;  // y of top-left corner of top-left pixel
    itsGeoTransform[4] = 0;
    itsGeoTransform[5] = -pixelH;  // pixel height (negative, north-up)

    itsProjectionWKT = corners.wkt;

    itsMissingValue =
        (itsReqParams.dataSource == QueryData) ? kFloatMissing : (float)gribMissingValue;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Capture target grid geometry from the first grid (engine) slice.
 */
// ----------------------------------------------------------------------

void GeoTiffStreamer::captureGridGeometry(const QueryServer::Query& gridQuery)
{
  try
  {
    itsWidth = itsNX;
    itsHeight = itsNY;

    if ((itsWidth < 1) || (itsHeight < 1))
      throw Fmi::Exception(BCP, "Invalid output grid size for GeoTIFF");

    bool projected = ((itsGridMetaData.projType != T::GridProjectionValue::LatLon) &&
                      (itsGridMetaData.projType != T::GridProjectionValue::RotatedLatLon));

    if (itsGridMetaData.projType == T::GridProjectionValue::RotatedLatLon)
      throw Fmi::Exception(BCP, "GeoTIFF output is not supported for rotated latlon geometry");

    size_t xN = itsReqGridSizeX;
    size_t yN = itsReqGridSizeY;
    size_t xStep = (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].first : 1);
    size_t yStep = (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].second : 1);

    OGRSpatialReference* geometrySRS = itsResources.getGeometrySRS();

    if (!geometrySRS)
      throw Fmi::Exception(BCP, "Grid geometry spatial reference is not set");

    const auto& coords = gridQuery.mQueryParameterList.front().mCoordinates;

    if (coords.size() != (xN * yN))
      throw Fmi::Exception(BCP,
                           "Number of coordinates (" + Fmi::to_string(coords.size()) +
                               ") and grid size (" + Fmi::to_string(xN) + "/" + Fmi::to_string(yN) +
                               ") mismatch");

    // Corner cell-center coordinates in the target spatial reference. The grid query coordinates
    // are geographic (lon/lat); for projected output they are transformed to the target CRS.

    NFmiPoint p0;
    NFmiPoint pN;

    if (projected)
    {
      OGRSpatialReference llSRS;
      llSRS.CopyGeogCSFrom(geometrySRS);

      // The grid query coordinates are geographic in (lon,lat) order. Force
      // traditional GIS axis order on both sides so the transform interprets the
      // input as (lon,lat) and returns (easting,northing); otherwise authority
      // axis order (lat,lon) on the geographic CRS swaps the coordinates.
      llSRS.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
      geometrySRS->SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);

      OGRCoordinateTransformation* ct =
          itsResources.getCoordinateTransformation(&llSRS, geometrySRS);

      double xc[] = {coords[0].x(), coords[coords.size() - 1].x()};
      double yc[] = {coords[0].y(), coords[coords.size() - 1].y()};
      int pabSuccess[2];

      if (!(ct->Transform(2, xc, yc, nullptr, pabSuccess) && pabSuccess[0] && pabSuccess[1]))
        throw Fmi::Exception(BCP, "Failed to transform grid corner coordinates");

      p0 = NFmiPoint(xc[0], yc[0]);
      pN = NFmiPoint(xc[1], yc[1]);
    }
    else
    {
      p0 = NFmiPoint(coords[0].x(), coords[0].y());
      pN = NFmiPoint(coords[coords.size() - 1].x(), coords[coords.size() - 1].y());

      // The longitudes of a grid crossing the 180th meridian must increase continuously

      if ((xN > 1) && (pN.X() < p0.X()))
      {
        double lonStep = coords[1].x() - coords[0].x();
        if ((lonStep > 0) || (lonStep < -180))
          pN = NFmiPoint(pN.X() + 360, pN.Y());
      }
    }

    double stepX = xStep * ((itsWidth > 1) ? ((pN.X() - p0.X()) / (xN - 1)) : 0.0);
    double stepY = yStep * ((itsHeight > 1) ? ((pN.Y() - p0.Y()) / (yN - 1)) : 0.0);

    double pixelW = (stepX != 0) ? std::fabs(stepX) : 1.0;
    double pixelH = (stepY != 0) ? std::fabs(stepY) : 1.0;

    itsFlipY = (stepY >= 0);

    double yTop = (stepY >= 0) ? (p0.Y() + (itsHeight - 1) * std::fabs(stepY)) : p0.Y();
    double xLeft = (stepX >= 0) ? p0.X() : (p0.X() - (itsWidth - 1) * std::fabs(stepX));

    itsGeoTransform[0] = xLeft - pixelW / 2;
    itsGeoTransform[1] = pixelW;
    itsGeoTransform[2] = 0;
    itsGeoTransform[3] = yTop + pixelH / 2;
    itsGeoTransform[4] = 0;
    itsGeoTransform[5] = -pixelH;

    itsProjectionWKT = getWKT(geometrySRS);
    itsMissingValue = (float)gribMissingValue;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

namespace
{
// Scale a querydata value, missing values are kept as is
float scaledQueryDataValue(float value, const std::pair<float, float>& scaling)
{
  if (value != kFloatMissing)
    value = (value + scaling.second) / scaling.first;
  return value;
}

// Scale a grid value unless it is from the grid content (already scaled). Missing values are
// replaced by the output missing value.
float scaledGridValue(float value,
                      bool gridContent,
                      const std::pair<float, float>& scaling,
                      float missingValue)
{
  if (value == ParamValueMissing)
    return missingValue;
  if (!gridContent)
    value = (value + scaling.second) / scaling.first;
  return value;
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Store the current slice's values as a north-up raster band.
 */
// ----------------------------------------------------------------------

void GeoTiffStreamer::storeBand()
{
  try
  {
    bool cropxy = (itsCropping.cropped && itsCropping.cropMan);
    size_t x0 = (cropxy ? itsCropping.bottomLeftX : 0);
    size_t y0 = (cropxy ? itsCropping.bottomLeftY : 0);
    size_t xN = (itsCropping.cropped ? (x0 + itsCropping.gridSizeX) : itsReqGridSizeX);
    size_t xStep = (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].first : 1);
    size_t yStep = (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].second : 1);

    Band band;
    band.values.resize(itsWidth * itsHeight);
    band.paramName = itsCurrentParamName;
    band.validTime = itsCurrentValidTime;
    band.level = itsCurrentLevel;
    band.hasLevel = itsCurrentHasLevel;

    string lvl = (band.hasLevel ? (" level=" + Fmi::to_string(band.level)) : "");
    band.description = band.paramName + lvl + " " + band.validTime;

    bool isQueryData = (itsReqParams.dataSource == QueryData);
    bool gridContent = (itsReqParams.dataSource == GridContent);

    const std::vector<float>* vVec = nullptr;
    if (!isQueryData)
      vVec = &(getValueListItem(itsGridQuery)->mValueVector);

    for (size_t r = 0; r < itsHeight; r++)
    {
      // GeoTIFF row r (0 = north). Map to the source/output row index (0 = south when flipping).
      size_t j = itsFlipY ? (itsHeight - 1 - r) : r;
      size_t srcY = y0 + j * yStep;
      float* out = &band.values[r * itsWidth];

      for (size_t i = 0; i < itsWidth; i++)
      {
        size_t srcX = x0 + i * xStep;
        if (isQueryData)
          out[i] = scaledQueryDataValue(itsGridValues[srcX][srcY], *itsScalingIterator);
        else
          out[i] = scaledGridValue(
              (*vVec)[(srcY * xN) + srcX], gridContent, *itsScalingIterator, itsMissingValue);
      }
    }

    itsBands.push_back(std::move(band));
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Write the collected raster bands into a multi-band GeoTIFF file.
 */
// ----------------------------------------------------------------------

void GeoTiffStreamer::writeFile()
{
  try
  {
    Spine::WriteLock lock(myGdalMutex);

    Fmi::gdalRegisterAll();

    GDALDriver* driver = GetGDALDriverManager()->GetDriverByName("GTiff");
    if (!driver)
      throw Fmi::Exception(BCP, "GDAL GTiff driver is not available");

    const char* creationOptions[] = {"COMPRESS=DEFLATE", "PREDICTOR=3", nullptr};

    CPLErrorReset();
    GDALDataset* ds = driver->Create(itsFilename.c_str(),
                                     (int)itsWidth,
                                     (int)itsHeight,
                                     (int)itsBands.size(),
                                     GDT_Float32,
                                     const_cast<char**>(creationOptions));
    if (!ds)
      throw Fmi::Exception(BCP, "Failed to create GeoTIFF file " + itsFilename)
          .addParameter("GDAL error", CPLGetLastErrorMsg());

    try
    {
      ds->SetGeoTransform(itsGeoTransform);

      if (!itsProjectionWKT.empty())
        ds->SetProjection(itsProjectionWKT.c_str());

      int bandNumber = 1;

      for (const auto& band : itsBands)
      {
        // The dataset is closed below and the temporary file removed by the destructor
        Fmi::check_cancelled();

        GDALRasterBand* rb = ds->GetRasterBand(bandNumber++);

        rb->SetNoDataValue(itsMissingValue);
        rb->SetDescription(band.description.c_str());
        rb->SetMetadataItem("PARAMETER", band.paramName.c_str());
        rb->SetMetadataItem("TIME", band.validTime.c_str());
        if (band.hasLevel)
          rb->SetMetadataItem("LEVEL", Fmi::to_string(band.level).c_str());

        CPLErr err = rb->RasterIO(GF_Write,
                                  0,
                                  0,
                                  (int)itsWidth,
                                  (int)itsHeight,
                                  const_cast<float*>(band.values.data()),
                                  (int)itsWidth,
                                  (int)itsHeight,
                                  GDT_Float32,
                                  0,
                                  0);
        if (err != CE_None)
          throw Fmi::Exception(BCP, "Failed to write GeoTIFF raster band")
              .addParameter("GDAL error", CPLGetLastErrorMsg());
      }
    }
    catch (...)
    {
      GDALClose(ds);
      throw;
    }

    GDALClose(ds);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Load chunk of querydata; called by DataStreamer for each slice.
 */
// ----------------------------------------------------------------------

void GeoTiffStreamer::getDataChunk(Engine::Querydata::Q q,
                                   const NFmiArea* area,
                                   NFmiGrid* grid,
                                   int level,
                                   const NFmiMetTime& mt,
                                   NFmiDataMatrix<float>& /* values */,
                                   string& chunk)
{
  try
  {
    if (itsMetaFlag)
    {
      captureGeometry(q, area, grid);
      itsMetaFlag = false;
    }

    itsCurrentParamName = itsParamIterator->name();
    itsCurrentValidTime = Fmi::to_iso_string(mt.PosixTime());
    itsCurrentLevel = level;
    itsCurrentHasLevel = !isSurfaceLevel(itsLevelType);

    // Values are read from 'itsGridValues' by storeBand(); set nonempty chunk to indicate data.

    chunk = " ";
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Load chunk of grid data; called by DataStreamer for each slice.
 */
// ----------------------------------------------------------------------

void GeoTiffStreamer::getGridDataChunk(const QueryServer::Query& gridQuery,
                                       int level,
                                       const NFmiMetTime& mt,
                                       string& chunk)
{
  try
  {
    if (itsMetaFlag)
    {
      captureGridGeometry(gridQuery);
      itsMetaFlag = false;
    }

    itsCurrentParamName = itsParamIterator->name();
    itsCurrentValidTime = Fmi::to_iso_string(mt.PosixTime());
    itsCurrentLevel = level;
    itsCurrentHasLevel = true;

    chunk = " ";
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

}  // namespace Download
}  // namespace Plugin
}  // namespace SmartMet
