// ======================================================================
/*!
 * \brief OGC API Coverages request handler
 *
 *        Handles /coverages requests following the OGC API - Coverages
 *        standard (OGC 19-087).  Provides REST endpoints for collection
 *        metadata, schema, conformance and coverage data retrieval with
 *        subsetting, field selection, scaling and CRS reprojection, and the
 *        generated OpenAPI definition (/coverages/api, /coverages/api/docs).
 */
// ======================================================================

#pragma once

#include <json/json.h>
#include <spine/OpenApi.h>
#include <map>
#include <memory>
#include <string>

namespace SmartMet::Engine::Geonames
{
class Engine;
}  // namespace SmartMet::Engine::Geonames
namespace SmartMet::Engine::Grid
{
class Engine;
}  // namespace SmartMet::Engine::Grid
namespace SmartMet::Engine::Querydata
{
class Engine;
}  // namespace SmartMet::Engine::Querydata
namespace SmartMet::Plugin::Download
{
class Config;
}  // namespace SmartMet::Plugin::Download
namespace SmartMet::Spine::HTTP
{
class Request;
class Response;
}  // namespace SmartMet::Spine::HTTP
namespace SmartMet::Spine
{
class Reactor;
}  // namespace SmartMet::Spine

namespace SmartMet
{
namespace Plugin
{
namespace Download
{
class CoveragesHandler
{
 public:
  CoveragesHandler() = default;
  CoveragesHandler(const CoveragesHandler &other) = delete;
  CoveragesHandler &operator=(const CoveragesHandler &other) = delete;
  ~CoveragesHandler() = default;

  void init(Config &config,
            Engine::Querydata::Engine *qEngine,
            Engine::Grid::Engine *gridEngine,
            Engine::Geonames::Engine *geoEngine);

  void requestHandler(const Spine::Reactor& theReactor,
                      const Spine::HTTP::Request &theRequest,
                      Spine::HTTP::Response &theResponse);

 private:
  // Metadata endpoint handlers
  void handleLandingPage(const Spine::HTTP::Request &theRequest,
                         Spine::HTTP::Response &theResponse);
  void handleConformance(const Spine::HTTP::Request &theRequest,
                         Spine::HTTP::Response &theResponse);
  void handleCollections(const Spine::HTTP::Request &theRequest,
                         Spine::HTTP::Response &theResponse);
  struct ParameterInfo
  {
    std::string name;
    std::string description;
    std::string unit;
  };

  Json::Value extent(const std::string& collectionId) const;
  Json::Value sourceExtent(const std::string& collectionId, const std::string& source) const;
  Json::Value sourceGrid(const std::string& collectionId,
                         const std::string& source,
                         const std::string& params) const;
  std::map<std::string, ParameterInfo> parameters(const std::string& collectionId) const;

  void handleCollection(const Spine::HTTP::Request &theRequest,
                        Spine::HTTP::Response &theResponse,
                        const std::string &collectionId);
  void handleSchema(const Spine::HTTP::Request &theRequest,
                    Spine::HTTP::Response &theResponse,
                    const std::string &collectionId);
  void handleOutline(const Spine::HTTP::Request& theRequest,
                     Spine::HTTP::Response& theResponse,
                     const std::string& collectionId);
  void handleCoverage(const Spine::HTTP::Request &theRequest,
                      Spine::HTTP::Response &theResponse,
                      const std::string &collectionId);

  Config *itsConfig = nullptr;
  Engine::Querydata::Engine *itsQEngine = nullptr;
  Engine::Grid::Engine *itsGridEngine = nullptr;
  Engine::Geonames::Engine *itsGeoEngine = nullptr;

  // The generated OpenAPI definition (/coverages/api), null if disabled
  std::unique_ptr<Spine::OpenAPI::Publisher> itsApi;
};

}  // namespace Download
}  // namespace Plugin
}  // namespace SmartMet
