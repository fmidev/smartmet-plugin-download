# OGC API Coverages interface (`/coverages`)

In addition to the legacy `/download` query-string interface, the download
plugin implements an [OGC API – Coverages](https://docs.ogc.org/DRAFTS/19-087.html)
(OGC 19-087) interface at `/coverages`. Both interfaces share the same
streaming and encoding infrastructure, so equivalent requests produce
identical binary output.

Note: OGC API Coverages is still a draft standard. The implemented core
concepts (subsetting, field selection, scaling, CRS) are stable, but details
may change before the standard is approved.

## Endpoints

All endpoints are accessed with HTTP GET. Metadata endpoints return JSON
(`Content-Type: application/json`).

| Endpoint | Description |
|---|---|
| `/coverages` | Landing page with links to conformance and collections |
| `/coverages/conformance` | Conformance declaration |
| `/coverages/collections` | List of available collections |
| `/coverages/collections/{collectionId}` | Metadata for a single collection |
| `/coverages/collections/{collectionId}/schema` | Field (parameter) schema |
| `/coverages/collections/{collectionId}/coverage` | Coverage data retrieval |
| `/coverages/api` | OpenAPI 3.1 definition of the interface (`f=html` for the documentation) |
| `/coverages/api/docs` | Documentation page rendered by Swagger UI |

A *collection* corresponds to a producer in download plugin terms: the
collection list is generated from the producers in the plugin configuration,
and the `{collectionId}` path segment selects the producer for data
retrieval. A collection ID that is not in the plugin configuration is still
accepted (with minimal metadata) if the querydata engine knows the producer.

## Conformance

The conformance declaration lists the implemented conformance classes:

- OGC API Common 1 — Core
- OGC API Common 2 — Collections and JSON
- OGC API Coverages 1 — Core
- OGC API Coverages 1 — Subsetting
- OGC API Coverages 1 — Field Selection
- OGC API Coverages 1 — Scaling
- OGC API Coverages 1 — CRS

## API definition

`/coverages/api` returns an OpenAPI 3.1 definition generated from the plugin
configuration: the collections, the output formats each producer allows, the
OGC parameters and the download plugin options accepted as extensions (marked
`x-fmi-extension`). The landing page links it with `rel=service-desc`, and the
documentation page `/coverages/api/docs` with `rel=service-doc`. The conformance
declaration and the collections are linked both with the relation type URIs OGC API - Common
requires (`http://www.opengis.net/def/rel/ogc/1.0/conformance` and `.../data`) and with the
short types `conformance` and `data`.

The documentation page shows the executed request with its full URL, and as bash (curl),
Python, R and JavaScript snippets. When the request has a time window (`datetime=start/end`,
or `starttime` and `endtime`), the bash, Python, R and JavaScript
"loop" snippets are scripts which repeat the request for consecutive days, weeks, months or
years and save each response to a file; each period ends one second before the next one
starts. The scripts use only curl and GNU date, the Python standard library, base R (4.0 or
newer) and Node.js (18 or newer). JSON and XML responses are shown as a collapsible tree (nodes are
built when opened and long arrays in pages of 200), with the original text view available. The
documentation is rendered by Swagger UI, whose files are served by the plugin
from a local directory (package `smartmet-swagger-ui`):

```
openapi:
{
	enabled            = true;   # default true
	ui                 = true;   # serve /coverages/api/docs, default true
	swagger_ui_dir     = "/usr/share/smartmet/swagger-ui";
	expand_collections = true;   # describe each collection with its output formats
	max_enum           = 1000;   # longer value lists are not listed
};
```

## Coverage retrieval parameters

The `/coverage` endpoint translates OGC API parameters to their
download-equivalent parameters and delegates to the shared streamer factory.

| OGC parameter | Download equivalent | Description |
|---|---|---|
| `properties` | `param` | Field (parameter) selection, comma-separated |
| `bbox` | `bbox` | Spatial subsetting; identical syntax in both APIs |
| `bbox-crs` | `bbox` | CRS of the `bbox` coordinates |
| `datetime` | `starttime`/`endtime` | Temporal subsetting (ISO 8601 instant or interval) |
| `subset` | `level`/`minlevel`/`maxlevel`/`starttime`/`endtime` | N-dimensional subsetting by named axis |
| `subset-crs` | `bbox` | CRS of the spatial axes of `subset` |
| `width`, `height` | `gridsize` | Number of cells along an axis |
| `resolution` | `gridsize`, `bbox`, `timestep` | Cell size in the units of the output CRS, time step |
| `scale-size` | `gridsize` | Older name: resample to a target grid size |
| `scale-axes` | `gridresolution` | Older name: per-axis grid resolution in kilometers |
| `scale-factor` | `gridstep` | Older name: uniform downsampling (every Nth cell) |
| `crs` | `projection` | Output coordinate reference system |
| `f` | `format` | Output format (MIME type or short name) |

### Field selection (`properties`)

Comma-separated parameter names or numeric IDs, exactly as accepted by the
`/download` `param` option:

```
properties=Temperature,DewPoint,WindSpeedMS
```

With grid data (`source=grid`), FMI-name format parameter names are used; see
the main README section *Data sources*.

### Output format (`f`)

Both MIME types and short names are accepted (case-insensitive):

| Value | Output format |
|---|---|
| `application/x-grib2`, `grib2` | GRIB edition 2 |
| `application/x-grib`, `grib1`, `grib` | GRIB edition 1 |
| `application/netcdf`, `application/x-netcdf`, `netcdf` | NetCDF 4 |
| `application/x-fmi-querydata`, `qd`, `querydata` | QueryData (FMI native) |

The default output format is **NetCDF**. QueryData output is available for
the querydata data source only.

### Temporal subsetting (`datetime`)

ISO 8601 instants and intervals, with `..` for an open interval bound:

```
datetime=2024-01-01T00:00:00Z              single instant
datetime=2024-01-01/2024-01-02             closed interval
datetime=../2024-01-02                     open start
datetime=2024-01-01/..                     open end
```

A single instant returns exactly one timestep, the one at that time: an instant
which is not a time of the data (of the latest model run unless `origintime` is
given) answers 404 Not Found. The legacy /download interface instead moves a
start time to the next time of the data. An open bound leaves the
corresponding end of the range at the data default (start or end of the
dataset).

### Axis subsetting (`subset`)

Syntax is `subset=axisName(low:high)` for a range or `subset=axisName(value)`
for a single value. Multiple axes are given comma-separated within a single
`subset` parameter:

```
subset=pressure(500:850)
subset=height(2)
subset=time("2024-01-01T00:00:00Z":"2024-01-02T00:00:00Z")
subset=pressure(500:850),time("2024-01-01":"2024-01-02")
```

Recognized axes:

| Axis | Mapping |
|---|---|
| `pressure`, `height`, `level` | Range → `minlevel`/`maxlevel`, single value → `level` |
| `time` | Range → `starttime`/`endtime`, single value → both |
| `Lat`, `Lon` | Both ranges together → `bbox=lon1,lat1,lon2,lat2` |
| `E`, `N` | Both ranges together, in the projected CRS given with `subset-crs` |

Either bound of a time or vertical range may be omitted or given as `*`
(`pressure(500:)`, `pressure(500:*)`). Quotes around time values are optional.

`Lat` and `Lon` must be given together and both as ranges with numeric ends,
for example `subset=Lat(60:70),Lon(20:30)`. One of them alone, a single value
(`Lat(60)`) or an open end (`Lat(60:*)`) is refused with 400 Bad Request, since
it would need the extent of the data in the output CRS. The same applies to `E`
and `N`.

The axis `time` cannot be given together with `datetime`, nor the spatial axes
together with `bbox`: both answer 400 Bad Request.

### CRS of the area (`bbox-crs`, `subset-crs`)

The coordinates of `bbox` and of the spatial axes of `subset` are longitudes and
latitudes by default. `bbox-crs` and `subset-crs` give another CRS, in the same
forms as `crs`:

```
bbox=250000,6650000,450000,6850000&bbox-crs=[EPSG:3067]
bbox=60,22,62,26&bbox-crs=EPSG:4326
subset=E(250000:450000),N(6650000:6850000)&subset-crs=[EPSG:3067]
```

The coordinates of `bbox` are in the axis order of the CRS: latitude first for
EPSG:4326 and northing first for example for EPSG:3879. The subset axes are `Lat`
and `Lon` for a geographic CRS and `E` and `N` for a projected one.

If the output is in another CRS, the area is the smallest rectangle in the output
CRS containing the given one. With `source=grid` the `crs` option is required if the
collection has several grids and the `properties` do not tell which one is requested.
The options are ignored if there is no `bbox` or spatial subset axis. The outline endpoint accepts `bbox-crs` too.

### Scaling (`resolution`, `width`, `height`)

```
width=300&height=400                      output grid of 300 x 400 cells
width=300                                 300 cells from west to east, native resolution
                                          from south to north
resolution=Lon(0.1),Lat(0.05)             cell size in degrees, geographic output CRS
resolution=E(1000),N(1000)                cell size in metres, projected output CRS
resolution=time(PT3H)                     every third hour
resolution=Lat(0.1),time(PT3H)&width=300  the options can be combined for different axes
resolution=                               native resolution
```

The spatial resolution is in the units of the output CRS, unlike in `scale-axes`, and the
axis names are those of the output CRS: `Lon` and `Lat`, or `E` and `N`. The cells have
exactly the given size. If the area is not a multiple of it, the coverage starts from the
lower left corner and ends at the last cell inside the area; `Content-Bbox` tells the
result.

An axis which is not scaled keeps its native resolution. If the output is not in the native
CRS, that is an estimate based on the cell size in kilometres.

The time resolution is an ISO 8601 duration of full minutes. Years and months are not
accepted since their length varies. The time steps are counted from midnight, so that
`PT3H` gives the times 00, 03, 06 and so on. They cover the times of the data unless
`datetime` or the subset axis `time` limits them.

The following answer 400 Bad Request:

- an unknown axis, an axis of another CRS or the same axis twice
- `width` with the resolution of `Lon` or `E`, `height` with that of `Lat` or `N`
- a resolution which is not positive, or less than two cells along an axis
- the resolution of `time` with a single time, or with `timestep` or `timesteps`
- any of these options with the older `scale-size`, `scale-axes` or `scale-factor`, or with
  `gridsize`, `gridresolution` or `gridstep`

If a grid data collection has several grids, the grid is recognized from the names of the
`properties`.

### Older scaling options (`scale-size`, `scale-axes`, `scale-factor`)

These options of the older drafts of the standard remain available, but new clients should
use the ones above.

```
scale-size=Lon(300),Lat(400)       output grid of 300 x 400 cells
scale-axes=Lon(0.5),Lat(0.5)       grid cell size 0.5 x 0.5 km
scale-factor=2                     take every 2nd cell on both axes
```

The `Axis(value)` wrappers are optional; plain `scale-size=300,400` is also
accepted. `scale-size` and `scale-axes` are mutually exclusive.
`scale-factor` maps to integer grid stepping (`gridstep=N,N`).

### CRS (`crs`)

Accepted forms:

- OGC CRS URIs: `http://www.opengis.net/def/crs/EPSG/0/4326`,
  `http://www.opengis.net/def/crs/OGC/1.3/CRS84` (treated as EPSG:4326)
- The same URIs with `https`
- EPSG codes: `epsg:4326` (case-insensitive), also as safe CURIEs (`[EPSG:4326]`)
- Any other CRS description GDAL understands (WKT or PROJ string). Newbase
  projection strings are **not** accepted, unlike in the `/download` API's
  `projection` option.

A GDAL description that matches a newbase projection (latlon, Mercator,
polar stereographic, azimuthal equidistant, Lambert conformal conic with the
WGS84 datum or a spherical earth and no false easting/northing or scaling) is
translated to the equivalent newbase projection string, so the output is
identical to the legacy `/download` API's. Geographic (non-projected) CRSs
are treated as latlon. If the CRS is omitted, the native projection of the
source data is used.

### Response headers

| Header | Description |
|---|---|
| `Content-Crs` | URI of the CRS of the coverage |
| `Content-Bbox` | Lower left and upper right corner of the coverage in that CRS, in its axis order |
| `Content-Datetime` | Time of the coverage, or its first and last time separated by a slash |

The corners are the centres of the corner cells of the returned grid, which may be
slightly outside the requested area. A box crossing the antimeridian has its west
edge greater than its east edge. Geographic output is always reported as CRS84.

A CRS without an EPSG code, such as the native polar stereographic and rotated
latlon grids of many models, has no URI. `Content-Crs` and `Content-Bbox` are then left
out, since coordinates without `Content-Crs` would be taken as CRS84. Give `crs` to get
them.

### Other parameters

Download parameters without an OGC equivalent are passed through unchanged
and may be combined with the OGC parameters:

| Parameter | Description |
|---|---|
| `source` | Data source: `querydata` (default), `grid`/`gridcontent`, `gridmapping` |
| `origintime` | Model run / analysis time selection |
| `starttime`, `endtime`, `timestep`, `timesteps` | Legacy time control (alternative to `datetime`) |
| `gridcenter` | Alternative bbox definition (center lon,lat + offsets in km); mutually exclusive with `bbox` |
| `packing`, `bitspervalue` | GRIB packing type and bits per value (0–32); must be given together, GRIB output only |
| `tablesversion` | GRIB2 tables version |
| `datum` | Datum shift handling |

## Collection metadata

`/coverages/collections/{collectionId}` returns OGC API Common collection
JSON with links to the coverage and schema resources, the supported output
format MIME types (QueryData is omitted when disabled for the producer), and
the supported CRS list. The `extent` comes from the metadata of the querydata
or grid engine:

- `spatial.bbox` — the area in CRS84
- `temporal` — the first and last time, the number of times and the time step
  (or the times themselves when the steps vary), and `x-smartmet-origintime`
- `vertical` — the levels, when there are several, and `x-smartmet-leveltype`
- `x-smartmet-grid` (querydata) — the native grid: the projection as WKT, the
  size, the resolution in kilometres and the corners in longitude and latitude
- `x-smartmet-grids` (grid data) — the geometries of the latest model run with
  their projections and sizes

The collection listing (`/coverages/collections`) gives the same descriptions.

## Outline endpoint

`/coverages/collections/{collectionId}/outline` tells what a coverage request
would cover before it is made, for clients choosing an area. It takes the
`bbox`, `bbox-crs`, `crs`, `resolution`, `width`, `height`, `scale-size`, `datetime`,
`properties` and `levels` options of the coverage request and returns a GeoJSON Feature:

- the geometry: the polygon in longitude and latitude the output grid covers.
  As in the coverage request, the bbox gives the longitude and latitude of the
  bottom left and the top right corner, and the area is the rectangle between
  them in the output CRS; without a bbox the area is the native grid
- `bbox`: that rectangle in the output CRS
- `grid`: the width and the height of the output grid, `estimated` when they
  are computed from the native resolution rather than given by the scaling options
- `times`, `parameters`, `levels`, `values` and `bytes` (as 32 bit floats)

## Schema endpoint

`/coverages/collections/{collectionId}/schema` returns a JSON Schema (draft
2020-12) document describing the available fields. It is built from the
plugin's NetCDF and GRIB parameter configuration tables (`netcdf.json`,
`grib.json`), with NetCDF entries preferred since they carry CF metadata.
Each property includes:

- `x-fmi-id` — newbase parameter ID
- `title` — CF long name (when configured)
- `x-ogc-propertyName` — CF standard name (when configured)
- `x-ogc-unit` — unit (when configured)

Only the parameters of the producer are listed, as given by the engine
metadata; parameters without a GRIB or NetCDF mapping are listed with the
description and unit of the data. A producer unknown to the engines gets all
configured parameters.

## Coverage response

Successful coverage requests stream the encoded data with:

- `Content-Type` matching the output format
  (`application/x-grib2`, `application/x-grib`, `application/netcdf`,
  `application/x-fmi-querydata`)
- `Content-Disposition: attachment; filename=...`
- `Cache-Control: public, max-age=60` and matching `Expires`/`Last-Modified`
- `Access-Control-Allow-Origin: *`

Responses use chunked HTTP streaming, so large downloads start immediately.

## Error handling

Errors are returned as RFC 7807 problem details
(`Content-Type: application/problem+json`, members `title`, `status` and
`detail`), as OGC API – Common specifies:

- Unknown resource paths return `404 Not Found`.
- Request processing errors return `400 Bad Request`. The error message
  (truncated to 300 characters) is also in the `X-Download-Error` response
  header.

## Examples

Surface temperature as GRIB2, four timesteps, resampled to a 45 x 50 grid
within a bounding box:

```
/coverages/collections/pal_skandinavia/coverage?properties=Temperature&f=grib2&datetime=2024-01-01T00:00:00Z/2024-01-01T12:00:00Z&scale-size=Lon(45),Lat(50)&bbox=15,58,38,71
```

Reprojected to EPSG:4326 using a grid center definition:

```
/coverages/collections/pal_skandinavia/coverage?properties=Temperature&f=grib2&gridcenter=25,60,200,200&crs=epsg:4326
```

Pressure level subset as NetCDF (default format):

```
/coverages/collections/harmonie_scandinavia_pressure/coverage?properties=Temperature,Humidity&subset=pressure(500:850)&datetime=2024-01-01/2024-01-02
```

Grid data source with FMI-name parameter format:

```
/coverages/collections/SMARTMET/coverage?source=grid&properties=T-K:SMARTMET:1096:6:2:1&f=grib2
```
