#include "Plugin.h"
#include "DatabaseDictionariesPlusGeonames.h"
#include "FileDictionariesPlusGeonames.h"
#include "PoDictionariesPlusGeonames.h"
#include <boost/algorithm/string.hpp>
#include <boost/bind/bind.hpp>
#include <boost/lexical_cast.hpp>
#include <calculator/Settings.h>
#include <calculator/TextGenPosixTime.h>
#include <calculator/WeatherArea.h>
#include <engines/geonames/Engine.h>
#include <engines/geonames/WktGeometry.h>
#include <engines/gis/Engine.h>
#include <engines/gis/Normalize.h>
#include <macgyver/Cancellation.h>
#include <macgyver/DateTime.h>
#include <macgyver/Exception.h>
#include <macgyver/StringConversion.h>
#include <macgyver/TimeFormatter.h>
#include <newbase/NFmiPoint.h>
#include <spine/Convenience.h>
#include <spine/Location.h>
#include <spine/Reactor.h>
#include <spine/SmartMet.h>
#include <spine/Thread.h>
#include <textgen/Dictionary.h>
#include <textgen/DictionaryFactory.h>
#include <textgen/Document.h>
#include <textgen/MessageLogger.h>
#include <textgen/TextFormatter.h>
#include <textgen/TextFormatterFactory.h>
#include <textgen/TextGenerator.h>
#include <algorithm>
#include <cstddef>
#include <iostream>
#include <list>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace SmartMet
{
namespace Plugin
{
namespace Textgen
{
#define CACHE_EXPIRATION_TIME_SEC 60
#define LAND_MASK_NAME "land"
#define COAST_MASK_NAME "coast"
#define PRODUCT_PARAM "product"
#define DEFAULT_PRODUCT_NAME "default"
#define AREA_PARAM "area"
#define FORECASTTIME_PARAM "forecasttime"
#define LANGUAGE_PARAM "language"
#define FORMATTER_PARAM "formatter"
#define LONLAT_PARAM "lonlat"
#define GEOID_PARAM "geoid"
#define POSTGIS_PARAM "postgis"
#define POSTGIS_HOST_PARAM "host"
#define POSTGIS_PORT_PARAM "port"
#define POSTGIS_DBNAME_PARAM "dbname"
#define POSTGIS_USERNAME_PARAM "username"
#define POSTGIS_PASSWORD_PARAM "password"
#define POSTGIS_SCHEMA_PARAM "schema"
#define POSTGIS_TABLE_PARAM "table"
#define POSTGIS_FIELD_PARAM "field"
#define POSTGIS_CLIENT_ENCODING_PARAM "client_encoding"

namespace
{
SmartMet::Spine::MutexType gDictionaryMutex;

// Releases the text generator settings of the thread when the request ends, also when the
// request is cancelled
class SettingsReleaser
{
 public:
  SettingsReleaser() = default;
  ~SettingsReleaser() { Settings::release(); }
  SettingsReleaser(const SettingsReleaser& other) = delete;
  SettingsReleaser(SettingsReleaser&& other) = delete;
  SettingsReleaser& operator=(const SettingsReleaser& other) = delete;
  SettingsReleaser& operator=(SettingsReleaser&& other) = delete;
};

std::string mmap_string(const SmartMet::Spine::HTTP::ParamMap& mmap,
                        const std::string& key,
                        const std::string& default_value = "")
{
  try
  {
    if (mmap.find(key) == mmap.end())
      return default_value;

    return mmap.find(key)->second;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

bool parse_forecasttime_parameter(const std::string& forecasttime_string,
                                  TextGenPosixTime& forecasttime,
                                  std::string& errorMessage)
{
  try
  {
    if (!forecasttime_string.empty())
    {
      if (forecasttime_string.size() < 12)
      {
        errorMessage = "forecasttime parameter format is YYYYMMDDHHMM[SS]";
        return false;
      }
      auto year = boost::lexical_cast<short>(forecasttime_string.substr(0, 4).c_str());
      auto month = boost::lexical_cast<short>(forecasttime_string.substr(4, 2).c_str());
      auto day = boost::lexical_cast<short>(forecasttime_string.substr(6, 2).c_str());
      auto hour = boost::lexical_cast<short>(forecasttime_string.substr(8, 2).c_str());
      auto min = boost::lexical_cast<short>(forecasttime_string.substr(10, 2).c_str());
      short sec = 0;
      if (forecasttime_string.size() > 12)
        sec = boost::lexical_cast<short>(forecasttime_string.substr(12, 2).c_str());

      forecasttime = TextGenPosixTime(year, month, day, hour, min, sec);
    }

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// Convert a bbox parameter value 'lon,lat,lon,lat[:radius] [as name]' to a WKT polygon
std::string bbox_to_wkt(const std::string& bbox_value)
{
  std::string bbox_name;
  std::string bbox_string = bbox_value;
  size_t name_pos = bbox_string.find(" as ");
  if (name_pos != std::string::npos)
  {
    bbox_name = bbox_string.substr(name_pos + 4);
    bbox_string = bbox_string.substr(0, name_pos);
  }
  size_t radius_pos = bbox_string.find(':');
  std::string radius;
  if (radius_pos != std::string::npos)
  {
    radius = bbox_string.substr(radius_pos + 1);
    bbox_string = bbox_string.substr(0, radius_pos);
  }
  std::vector<std::string> parts;
  boost::algorithm::split(parts, bbox_string, boost::algorithm::is_any_of(","));
  if (parts.size() != 4)
    throw Fmi::Exception(BCP,
                         "Invalid bbox parameter " + bbox_string +
                             ", should be in format 'lon,lat,lon,lat[:radius] [as name]'!");

  std::string wktString("POLYGON((");
  wktString += (parts[0] + " " + parts[1] + ", ");
  wktString += (parts[0] + " " + parts[3] + ", ");
  wktString += (parts[2] + " " + parts[3] + ", ");
  wktString += (parts[2] + " " + parts[1] + ", ");
  wktString += (parts[0] + " " + parts[1] + "))");
  if (!radius.empty())
    wktString += (":" + radius);
  if (!bbox_name.empty())
    wktString += (" as " + bbox_name);
  return wktString;
}

using NamedWeatherAreas = std::vector<std::pair<std::string, TextGen::WeatherArea>>;

// Add the area of a place or a coordinate point
void add_place_area(const Spine::Location& loc,
                    const Config& config,
                    const std::string& areasource,
                    NamedWeatherAreas& weatherAreaVector)
{
  if (loc.feature.substr(0, 3) == "ADM" && config.geoObjectExists(loc.name, areasource))
    weatherAreaVector.emplace_back(loc.name + areasource + "_place1",
                                   config.makePostGisArea(loc.name, areasource));
  else
  {
    auto geoname = loc.name;
    Engine::Gis::normalize_string(geoname);
    // The radius is in the area id, which is a part of the forecast cache key
    const double radius = (loc.radius && loc.radius >= 5.0) ? loc.radius : 0.0;
    weatherAreaVector.emplace_back(
        geoname + "_" + Fmi::to_string(loc.longitude) + "_" + Fmi::to_string(loc.latitude) + "_" +
            Fmi::to_string(radius) + "_place2",
        TextGen::WeatherArea(NFmiPoint(loc.longitude, loc.latitude), geoname, radius));
  }
}

// Add a named area from the PostGIS database, false if it is not found
bool add_named_area(const Spine::Location& loc,
                    const Config& config,
                    const std::string& areasource,
                    NamedWeatherAreas& weatherAreaVector,
                    std::string& errorMessage)
{
  if (config.geoObjectExists(loc.name, areasource))
  {
    weatherAreaVector.emplace_back(loc.name + areasource + "_area1",
                                   config.makePostGisArea(loc.name, areasource));
  }
  else
  {
    if (!areasource.empty())
      errorMessage += "Area " + loc.name + " (areasource: " + areasource +
                      ") not found in PostGIS database!";
    else
      errorMessage += "Area " + loc.name + " not found in PostGIS database!";
    return false;
  }
  return true;
}

// Maximum number of wkt parameters in a request
const std::size_t max_wkt_parameters = 20;

// Add an area given as WKT, false if the WKT type is not supported
bool add_wkt_area(const Spine::Location& loc,
                  const Engine::Geonames::WktGeometries& wktGeometries,
                  NamedWeatherAreas& weatherAreaVector)
{
  Spine::LocationPtr wktLocation = wktGeometries.getLocation(loc.name);
  Spine::Location::LocationType wktType = wktLocation->type;
  //        TextGen::WeatherArea wktWeatherArea(NFmiPoint(0.0, 0.0));
  // The area id is a part of the forecast cache key: it must contain the geometry and not
  // only the alias, which different areas may share
  const std::string wktId = loc.name;
  std::string wktName = loc.name;
  size_t wktNamePos = wktName.find(" as ");
  if (wktNamePos != std::string::npos)
    wktName = wktName.substr(wktNamePos + 4);
  // The ' as <name>' alias is request-controlled and ends up in the text/html
  // response (debug log and the HTML formatter header) unescaped. Drop HTML
  // metacharacters so it cannot inject markup/script. (Reflected XSS.)
  wktName.erase(std::remove_if(wktName.begin(),
                               wktName.end(),
                               [](char c) {
                                 return c == '<' || c == '>' || c == '&' || c == '"' ||
                                        c == '\'';
                               }),
                wktName.end());
  switch (wktType)
  {
    case Spine::Location::LocationType::CoordinatePoint:
    {
      int coordinate_string_len = (loc.name.find(')') - loc.name.find('(')) - 1;
      std::string coordinates =
          loc.name.substr(loc.name.find('(') + 1, coordinate_string_len);
      double lon = Fmi::stod(coordinates.substr(0, coordinates.find(' ')));
      double lat = Fmi::stod(coordinates.substr(coordinates.find(' ') + 1));
      const double radius = (loc.radius && loc.radius >= 5.0) ? loc.radius : 0.0;
      weatherAreaVector.emplace_back(
          wktId + "_" + Fmi::to_string(radius) + "_wkt1",
          TextGen::WeatherArea(NFmiPoint(lon, lat), wktName, radius));
      break;
    }
    case Spine::Location::LocationType::Area:
    case Spine::Location::LocationType::Path:
    {
      weatherAreaVector.emplace_back(
          wktId + "_wkt2",
          TextGen::WeatherArea(wktGeometries.getSvgPath(loc.name), wktName));
      break;
    }
    default:
    {
      std::cout << "WKT type not supported: " << wktType << '\n';
      return false;
    }
  }
  return true;
}

bool parse_location_parameters(
    const Spine::HTTP::Request& theRequest,
    const Config& config,
    const SmartMet::Engine::Geonames::Engine& geoEngine,
    const std::string& language,
    std::vector<std::pair<std::string, TextGen::WeatherArea>>& weatherAreaVector,
    std::string& errorMessage)
{
  try
  {
    Spine::HTTP::Request httpRequest = theRequest;

    // If bbox-parameter exists, convert it to wkt-parameter
    std::optional<std::string> bbox_param_value = httpRequest.getParameter("bbox");
    if (bbox_param_value)
    {
      std::string wktString = bbox_to_wkt(*bbox_param_value);

      httpRequest.removeParameter("bbox");
      httpRequest.setParameter("wkt", wktString);
    }

    if (httpRequest.getParameterList("wkt").size() > max_wkt_parameters)
    {
      errorMessage += "Too many wkt parameters, maximum is " + std::to_string(max_wkt_parameters);
      return false;
    }

    auto tagged_locations = geoEngine.parseLocations(httpRequest);

    if (tagged_locations.empty())
    {
      errorMessage += "No locations specified";
      return false;
    }

    std::optional<std::string> areasource = httpRequest.getParameter("areasource");
    if (!areasource)
      areasource = "";

    // WKT geometries are built once for all wkt locations when first needed
    std::optional<Engine::Geonames::WktGeometries> wktGeometries;

    for (const auto& tagged_loc : tagged_locations.locations())
    {
      const auto& loc = *tagged_loc.loc;
      // std::string shapename = (loc.name + *areasource);

      switch (loc.type)
      {
        case Spine::Location::LocationType::Place:
        case Spine::Location::LocationType::CoordinatePoint:
        {
          add_place_area(loc, config, *areasource, weatherAreaVector);
          break;
        }
        case Spine::Location::LocationType::Area:
        {
          if (!add_named_area(loc, config, *areasource, weatherAreaVector, errorMessage))
            return false;
          break;
        }
        case Spine::Location::LocationType::BoundingBox:
        {
          // We should never end up here because bbox parameter is converted to wkt parameter
          throw Fmi::Exception(BCP,
                               "Something wrong: BoundingBox should be handled as WKT POLYGON!");
        }
        case Spine::Location::LocationType::Wkt:
        {
          if (!wktGeometries)
            wktGeometries = geoEngine.getWktGeometries(tagged_locations, language);
          if (!add_wkt_area(loc, *wktGeometries, weatherAreaVector))
            return false;
          break;
        }
        case Spine::Location::LocationType::Path:
        {
          errorMessage += "paths not supported";
          return false;
        }
      }
    }

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Location parameter parsing failed!");
  }
}

// Limits for request overrides of configured settings. The shipped product configurations
// use at most 4 days and 9 sections, these limits only stop requests which would make
// the text generator allocate and process huge periods or section/content lists.
const int max_override_days = 31;
const std::size_t max_override_list_size = 10;

// Validate a request value which overrides the configured value of the given setting
void validate_setting_override(const std::string& key, const std::string& value)
{
  // A configured value starting with '@' names a file whose contents (or output) is
  // inserted into the text. A request may change the text but not the file.
  const auto first = value.find_first_not_of(" \t\r\n");
  if (first != std::string::npos && value[first] == '@')
    throw Fmi::Exception(BCP,
                         "Invalid value for setting " + key + ": file references not allowed");

  if (boost::iends_with(key, "::days") || boost::iends_with(key, "::startday"))
  {
    int n = 0;
    try
    {
      std::size_t pos = 0;
      n = std::stoi(value, &pos);
      if (pos != value.size())
        throw std::invalid_argument("trailing characters");
    }
    catch (...)
    {
      throw Fmi::Exception(BCP, "Invalid value for setting " + key + ": not an integer");
    }
    if (n < -max_override_days || n > max_override_days)
      throw Fmi::Exception(BCP,
                           "Value for setting " + key + " is out of range, maximum is " +
                               std::to_string(max_override_days));
  }
  else if (boost::iends_with(key, "::sections") || boost::iends_with(key, "::content"))
  {
    std::vector<std::string> items;
    boost::algorithm::split(items, value, boost::algorithm::is_any_of(","));
    if (items.size() > max_override_list_size)
      throw Fmi::Exception(BCP,
                           "Too many values for setting " + key + ", maximum is " +
                               std::to_string(max_override_list_size));
    std::set<std::string> unique_items;
    for (auto& item : items)
    {
      boost::algorithm::trim(item);
      if (!unique_items.insert(item).second)
        throw Fmi::Exception(BCP, "Duplicate value '" + item + "' for setting " + key);
    }
  }
}

std::string get_setting_string(const std::string& key,
                               const std::string& default_value,
                               const SmartMet::Spine::HTTP::ParamMap& params,
                               std::string& modified_params)
{
  for (const auto& p : params)
  {
    // A request parameter may override a configured setting only when its name matches
    // the setting key on a "::" segment boundary (or the whole key). The previous plain
    // suffix match let a short parameter name (e.g. "mat") override an unrelated setting
    // (e.g. "...::format"), giving the request control over settings it should not reach.
    if (!p.first.empty() &&
        (boost::iequals(key, p.first) || boost::iends_with(key, "::" + p.first)))
    {
      if (p.second != default_value)
      {
        validate_setting_override(key, p.second);
#ifdef MYDEBUG
        std::cout << key << " -> replacing " << default_value << " with " << p.second << '\n';
#endif
        if (!modified_params.empty())
          modified_params += ";";
        modified_params += (key + "=" + p.second);
      }
      return p.second;
    }
  }

  return default_value;
}

void set_textgen_settings(const ProductConfig& config,
                          const SmartMet::Spine::HTTP::ParamMap& params,
                          std::string& modified_params)
{
  try
  {
#ifdef MYDEBUG
    std::cout << "*** Test generator settings ***\n";
#endif
    // frostseason-parameter is used by old stories
    Settings::set("textgen::frostseason", (config.isFrostSeason() ? "true" : "false"));

    // Parameter mappings
    ParameterMappings pm = config.getParameterMappings();
    for (const auto& item : pm)
      Settings::set(item.first, item.second);

    // forecasts and the querydata
    for (unsigned int i = 0; i < config.numberOfForecastDataConfigs(); i++)
    {
      const auto& forecast_item = config.getForecastDataConfig(i);
      Settings::set("textgen::" + forecast_item.first, forecast_item.second);
#ifdef MYDEBUG
      if (i == 0)
        std::cout << "Querydata:\n";
      std::cout << "textgen::" + forecast_item.first << "=" << forecast_item.second << '\n';
#endif
    }

    // unit formats
    for (unsigned int i = 0; i < config.numberOfUnitFormatConfigs(); i++)
    {
      const auto& unit_format_item = config.getUnitFormatConfig(i);
      std::string setting_string = get_setting_string(
          unit_format_item.first, unit_format_item.second, params, modified_params);

      Settings::set("textgen::units::" + unit_format_item.first + "::format", setting_string);
#ifdef MYDEBUG
      if (i == 0)
        std::cout << "\nUnits:\n" std::cout
                  << "textgen::units::" + unit_format_item.first + "::format" << "="
                  << unit_format_item.second << '\n';
#endif
    }

    // output document
    for (unsigned int i = 0; i < config.numberOfOutputDocumentConfigs(); i++)
    {
      const auto& output_document_config_item = config.getOutputDocumentConfig(i);
      std::string setting_string = get_setting_string(output_document_config_item.first,
                                                      output_document_config_item.second,
                                                      params,
                                                      modified_params);
      Settings::set(output_document_config_item.first, setting_string);
#ifdef MYDEBUG
      if (i == 0)
        std::cout << "\nOutput document:\n";
      std::cout << output_document_config_item.first << "=" << output_document_config_item.second
                << '\n';
#endif
    }

    // area parameters
    for (unsigned int i = 0; i < config.numberOfAreaConfigs(); i++)
    {
      const auto& area_config_item = config.getAreaConfig(i);
      Settings::set(area_config_item.first, area_config_item.second);
#ifdef MYDEBUG
      if (i == 0)
        std::cout << "\nAreas:\n";
      std::cout << area_config_item.first << "=" << area_config_item.second << '\n';
#endif
    }

    // forestfirewarnig parameters
    Settings::set("qdtext::forestfirewarning::directory", config.forestfirewarning_directory());
    for (unsigned int i = 0; i < config.numberOfFireWarningAreaCodes(); i++)
    {
      const auto& area_code_config_item = config.getFireWarningAreaCode(i);
      Settings::set(area_code_config_item.first, area_code_config_item.second);
#ifdef MYDEBUG
      if (i == 0)
        std::cout << "\nArea codes:\n";
      std::cout << area_code_config_item.first << "=" << area_code_config_item.second << '\n';
#endif
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void handle_exception(const SmartMet::Spine::HTTP::Request& theRequest,
                      SmartMet::Spine::HTTP::Response& theResponse,
                      const std::string& what,
                      const std::string& log,
                      SmartMet::Spine::HTTP::Status debugStatus,
                      bool isdebug)
{
  try
  {
    std::cerr << Spine::log_time_str() << " error: " << what << '\n'
              << "Query: " << theRequest.getURI() << '\n'
              << "ClientIP: " << theRequest.getClientIP() << '\n';

    if (isdebug)
    {
      std::string msg = "Error: " + what;
      theResponse.setContent(msg + "\n\n" + log);
      theResponse.setStatus(debugStatus);
    }
    else
    {
      theResponse.setStatus(SmartMet::Spine::HTTP::Status::internal_server_error);
    }

    // Remove newlines, make sure length is reasonable
    std::string msg = what;
    boost::algorithm::replace_all(msg, "\n", " ");
    msg = msg.substr(0, 100);
    theResponse.setHeader("X-TextGen-Error", msg);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

}  // namespace

bool Plugin::queryIsFast(const SmartMet::Spine::HTTP::Request& /*theRequest*/) const
{
  // Uses databases and such
  // Also, is rarely used interactively
  return false;
}
// ----------------------------------------------------------------------
/*!
 * \brief Perform a TextGen query
 */
// ----------------------------------------------------------------------
std::string Plugin::query(const SmartMet::Spine::Reactor& /*theReactor*/,
                          const SmartMet::Spine::HTTP::Request& theRequest,
                          const SmartMet::Spine::HTTP::Response& /* theResponse */)
{
  try
  {
    // area_id,  WeatherArea pair
    std::vector<std::pair<std::string, TextGen::WeatherArea>> weatherAreaVector;
    SmartMet::Spine::HTTP::ParamMap queryParameters(theRequest.getParameterMap());
    std::string errorMessage;

    // Take the lock before verifyHttpRequestParameters, which reads the product configurations
    // that a configuration reload may replace
    SmartMet::Spine::ReadLock lock(itsConfig.itsConfigUpdateMutex);

    if (!verifyHttpRequestParameters(queryParameters, errorMessage))
      throw Fmi::Exception(BCP, errorMessage);

    std::string product_name(mmap_string(queryParameters, PRODUCT_PARAM, DEFAULT_PRODUCT_NAME));
    const ProductConfig& config = itsConfig.getProductConfig(product_name);
    bool configIsModified = config.isModified(CACHE_EXPIRATION_TIME_SEC);

    // set text generator settings (stored in thread local storage)
    std::string modified_params;
    set_textgen_settings(config, queryParameters, modified_params);

    std::string languageParam = mmap_string(queryParameters, LANGUAGE_PARAM);

    if (!parse_location_parameters(
            theRequest, itsConfig, *itsGeoEngine, languageParam, weatherAreaVector, errorMessage))
    {
      throw Fmi::Exception(BCP, errorMessage);
    }

    std::string formatter_name(mmap_string(queryParameters, FORMATTER_PARAM));

    TextGenPosixTime forecasttime;
    if (!parse_forecasttime_parameter(
            mmap_string(queryParameters, FORECASTTIME_PARAM), forecasttime, errorMessage))
    {
      throw Fmi::Exception(BCP, errorMessage);
    }
    TextGenPosixTime timestamp;
    std::stringstream timestamp_cachekey_ss;
    // generate forecast at least every CACHE_EXPIRATION_TIME_SEC seconds
    timestamp_cachekey_ss << (forecasttime.EpochTime() / CACHE_EXPIRATION_TIME_SEC);
    timestamp_cachekey_ss << ";" << (timestamp.EpochTime() / CACHE_EXPIRATION_TIME_SEC);

    std::string cache_key_common_part(
        mmap_string(queryParameters, PRODUCT_PARAM) + ";" + languageParam + ";" + formatter_name +
        ";" + mmap_string(queryParameters, POSTGIS_PARAM) + ";" + timestamp_cachekey_ss.str());

    const WeatherAreas& theMaskContainer = itsConfig.getProductMasks(product_name);

    bool masksExists(theMaskContainer.find(LAND_MASK_NAME) != theMaskContainer.end() &&
                     theMaskContainer.find(COAST_MASK_NAME) != theMaskContainer.end());

    TextGen::TextGenerator generator(
        masksExists ? TextGen::TextGenerator(theMaskContainer.at(LAND_MASK_NAME),
                                             theMaskContainer.at(COAST_MASK_NAME))
                    : TextGen::TextGenerator());

    std::string forecast_text;

    for (const auto& item : weatherAreaVector)
    {
      // The text of each area is generated separately
      Fmi::check_cancelled();

      const auto& area = item.second;
      const auto& area_id = item.first;
      std::string forecast_text_area;
      const auto& area_name = area.name();
      std::string cache_key = cache_key_common_part + ";" + area_id + ";" +
                              Fmi::to_string(area.isPoint()) + ";" + modified_params;

      // set timezone for the area (stored in thread local storage)
      TextGenPosixTime::SetThreadTimeZone(config.getAreaTimeZone(area_name));

      auto cache_result = itsForecastTextCache.find(cache_key);

      if (!configIsModified && cache_result)
      {
#ifdef MYDEBUG
        std::cout << "Fetching forecast from cache " << cache_key << '\n';
#endif
        forecast_text_area = cache_result->member;
      }
      else
      {
        // create formatter
        std::shared_ptr<TextGen::TextFormatter> formatter(
            TextGen::TextFormatterFactory::create(formatter_name));
        formatter->dictionary(itsDictionary);

#ifdef MYDEBUG
        std::cout << "Generating new forecast" << '\n';
#endif

        generator.time(forecasttime);

        const TextGen::Document document = generator.generate(area);

        // Do not hold the global dictionary lock for a cancelled request
        Fmi::check_cancelled();

        {
          SmartMet::Spine::WriteLock lock(gDictionaryMutex);
          itsDictionary->changeLanguage(languageParam);
          forecast_text_area = formatter->format(document);
        }

        cache_item ci;
        ci.member = forecast_text_area;
        // upsert, not insert: after a configuration change the old text is
        // still cached under the same key and insert would keep it
        itsForecastTextCache.upsert(cache_key, ci);
      }
      forecast_text += forecast_text_area;
    }

    return forecast_text;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Main content handler
 */
// ----------------------------------------------------------------------

void Plugin::requestHandler(SmartMet::Spine::Reactor& theReactor,
                            const SmartMet::Spine::HTTP::Request& theRequest,
                            SmartMet::Spine::HTTP::Response& theResponse)
{
  // thead specific stringstream logging
  MessageLogger logger("SmartMet::Plugin::TextGen::requestHandler");
  MessageLogger::open();

  try
  {
    // delete textgen settings of current thread when done
    SettingsReleaser settings_releaser;

    const bool isdebug = SmartMet::Spine::optional_bool(theRequest.getParameter("debug"), false);
    const bool print_log = Spine::optional_bool(theRequest.getParameter("printlog"), false);

    // Default expiration time
    const int expires_seconds = CACHE_EXPIRATION_TIME_SEC;

    // Now
    auto t_now = Fmi::SecondClock::universal_time();

    try
    {
      theResponse.setHeader("Access-Control-Allow-Origin", "*");

      std::string response = query(theReactor, theRequest, theResponse);
      theResponse.setStatus(SmartMet::Spine::HTTP::Status::ok);
      if (!isdebug)
        theResponse.setContent(response);
      else
        theResponse.setContent(response + "\n<pre>" + MessageLogger::str() + "</pre>");

      // Build cache expiration time info
      auto t_expires = t_now + Fmi::Seconds(expires_seconds);

      // The headers themselves
      std::shared_ptr<Fmi::TimeFormatter> tformat(Fmi::TimeFormatter::create("http"));

      std::string cachecontrol = "public, max-age=" + Fmi::to_string(expires_seconds);
      std::string expiration = tformat->format(t_expires);
      std::string modification = tformat->format(t_now);

      theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");
      theResponse.setHeader("Cache-Control", cachecontrol);
      theResponse.setHeader("Expires", expiration);
      theResponse.setHeader("Last-Modified", modification);

      if (response.empty())
      {
        std::cerr << "Warning: Empty input for request " << theRequest.getQueryString() << " from "
                  << theRequest.getClientIP() << '\n';
      }

#ifdef MYDEBUG
      std::cout << "Output:\n" << response << '\n';
#endif
    }
    catch (...)
    {
      Fmi::rethrow_if_cancelled();
      Fmi::Exception exception(BCP, "Operation failed!", nullptr);
      handle_exception(theRequest,
                       theResponse,
                       exception.what(),
                       MessageLogger::str(),
                       SmartMet::Spine::HTTP::Status::ok,
                       isdebug);
    }

    if (print_log)
      std::cout << MessageLogger::str() << '\n';
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Plugin constructor
 */
// ----------------------------------------------------------------------

Plugin::Plugin(SmartMet::Spine::Reactor* theReactor, const char* theConfig)
    : itsReactor(theReactor), itsModuleName("Textgen"), itsConfig(theConfig)
{
  try
  {
    if (theReactor->getRequiredAPIVersion() != SMARTMET_API_VERSION)
    {
      std::cerr << "*** TextGen plugin and Server SmartMet  API version mismatch ***\n";
      return;
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Plugin initialization
 */
// ----------------------------------------------------------------------

void Plugin::init()
{
  using namespace boost::placeholders;

  try
  {
    /* GeoEngine */
    itsGeoEngine = itsReactor->getEngine<SmartMet::Engine::Geonames::Engine>("Geonames", nullptr);

    /* GisEngine */
    itsGisEngine = itsReactor->getEngine<SmartMet::Engine::Gis::Engine>("Gis", nullptr);

    itsConfig.init(itsGisEngine.get());

    // Init caches
    itsForecastTextCache.resize(boost::numeric_cast<size_t>(itsConfig.getForecastTextCacheSize()));

    /* Initialize dictionary */
    const auto& dictionary_name = itsConfig.dictionary();
    if (dictionary_name == "multimysqlplusgeonames")
      itsDictionary = std::make_shared<DatabaseDictionariesPlusGeonames>("mysql");
    else if (dictionary_name == "multipostgresqlplusgeonames")
      itsDictionary = std::make_shared<DatabaseDictionariesPlusGeonames>("postgresql");
    else if (dictionary_name == "multifileplusgeonames")
      itsDictionary = std::make_shared<FileDictionariesPlusGeonames>();
    else if (dictionary_name == "multipoplusgeonames")
      itsDictionary = std::make_shared<PoDictionariesPlusGeonames>();
    else
      itsDictionary = static_cast<std::shared_ptr<TextGen::Dictionary>>(
          (TextGen::DictionaryFactory::create(dictionary_name)));
    // Fall back to the path where smartmet-library-textgen installs its .po
    // files so that unconfigured deployments — including the integration tests
    // — pick up the library's dictionaries automatically.
    const std::string& dictionaries = itsConfig.fileDictionaries().empty()
                                          ? std::string("/usr/share/smartmet/textgen")
                                          : itsConfig.fileDictionaries();
    Settings::set("textgen::filedictionaries", dictionaries);
    Settings::set("textgen::podictionaries", dictionaries);

    const std::string dictionaryId = itsDictionary->getDictionaryId();
    if (dictionaryId == "mysql" || dictionaryId == "postgresql")
    {
      const db_connect_info& dci = itsConfig.getDatabaseConnectInfo(dictionaryId);

      // Database dictionary
      Settings::set("textgen::host", dci.host);
      Settings::set("textgen::port", Fmi::to_string(dci.port));
      Settings::set("textgen::user", dci.username);
      Settings::set("textgen::passwd", dci.password);
      Settings::set("textgen::database", dci.database);
      Settings::set("textgen::schema", dci.schema);
      Settings::set("textgen::encoding", dci.encoding);
      Settings::set("textgen::connect_timeout", Fmi::to_string(dci.connect_timeout));

#ifdef MYDEBUG
      std::cout << "Database dictionary for " << dictionary << ":\n"
                << "textgen::host=" << dci.host << '\n'
                << "textgen::port=" << dci.port << '\n'
                << "textgen::user=" << dci.username << '\n'
                << "textgen::passwd=" << dci.password << '\n'
                << "textgen::database=" << dci.database << '\n'
                << "textgen::schema=" << dci.schema << '\n'
                << "textgen::encoding=" << dci.encoding << '\n'
                << "textgen::connect_timeout=" << dci.connect_timeout << '\n'
                << "textgen::filedictionaries=" << itsConfig.fileDictionaries() << '\n'
                << "textgen::frostseason=" << (config.isFrostSeason() ? "true" : "false") << '\n'
                << '\n';
#endif
    }

    itsDictionary->geoinit(itsGeoEngine.get());

    // Read all languages at init
    for (const auto& lang : itsConfig.supportedLanguages())
      itsDictionary->init(lang);

    if (!itsReactor->addContentHandler(this,
                                       Spine::Reactor::HandlerOptions(itsConfig.defaultUrl()),
                                       boost::bind(&Plugin::callRequestHandler, this, _1, _2, _3)))
      throw Fmi::Exception(BCP, "Failed to register textgen content handler");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Shutdown the plugin
 */
// ----------------------------------------------------------------------

void Plugin::shutdown()
{
  std::cout << "  -- Shutdown requested (textgenplugin)\n";
  itsConfig.shutdown();
}

// ----------------------------------------------------------------------
/*!
 * \brief Return the plugin name
 */
// ----------------------------------------------------------------------

const std::string& Plugin::getPluginName() const
{
  return itsModuleName;
}

// ----------------------------------------------------------------------
/*!
 * \brief Return the required version
 */
// ----------------------------------------------------------------------

int Plugin::getRequiredAPIVersion() const
{
  return SMARTMET_API_VERSION;
}

// check that minimum number of parameters are defined and set default values

bool Plugin::verifyHttpRequestParameters(SmartMet::Spine::HTTP::ParamMap& queryParameters,
                                         std::string& errorMessage)
{
  try
  {
    std::string product_name(mmap_string(queryParameters, PRODUCT_PARAM, DEFAULT_PRODUCT_NAME));

    if (!itsConfig.productConfigExists(product_name))
    {
      errorMessage = "Configuration missing for product '" + product_name + "'";
      return false;
    }

    const ProductConfig& config(itsConfig.getProductConfig(product_name));

    // set default values
    if (queryParameters.find(LANGUAGE_PARAM) == queryParameters.end())
      queryParameters.insert(make_pair(LANGUAGE_PARAM, config.language()));

    if (queryParameters.find(FORMATTER_PARAM) == queryParameters.end())
      queryParameters.insert(make_pair(FORMATTER_PARAM, config.formatter()));

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

Fmi::Cache::CacheStatistics Plugin::getCacheStats() const
{
  Fmi::Cache::CacheStatistics ret;

  ret.insert(std::make_pair("Textgen::forecast_text_cache", itsForecastTextCache.statistics()));

  return ret;
}

}  // namespace Textgen
}  // namespace Plugin
}  // namespace SmartMet

/*
 * Server knows us through the 'SmartMetPlugin' virtual interface, which
 * the 'Plugin' class implements.
 */

extern "C" SmartMetPlugin* create(SmartMet::Spine::Reactor* them, const char* config)
{
  return new SmartMet::Plugin::Textgen::Plugin(them, config);
}

extern "C" void destroy(SmartMetPlugin* us)
{
  // This will call 'Plugin::~Plugin()' since the destructor is virtual
  delete us;  // NOLINT
}
