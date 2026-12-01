#pragma once

namespace duckdb {

static constexpr const char DUCKGL_FEATURE_SQL[] = R"ducksql(
-- Wrap a longitude into the half-open interval from −180° to 180°.
CREATE MACRO main.duckgl_wrap_longitude(lon_deg) AS
CASE WHEN isfinite(lon_deg::DOUBLE) THEN ((lon_deg::DOUBLE % 360 + 540) % 360) - 180 END;

-- Return the shortest signed eastward change in longitude. A half-turn gives −180°.
CREATE MACRO main.duckgl_longitude_delta(from_lon, to_lon) AS
duckgl_wrap_longitude(duckgl_wrap_longitude(to_lon) - duckgl_wrap_longitude(from_lon));

-- Measure great-circle distance in kilometres on a sphere of mean radius 6371.0088 km.
CREATE MACRO main.duckgl_distance_km(lon1, lat1, lon2, lat2) AS
CASE WHEN isfinite(lon1::DOUBLE) AND lat1 BETWEEN -90 AND 90 AND isfinite(lon2::DOUBLE) AND lat2 BETWEEN -90 AND 90 THEN
    12742.0176 * asin(sqrt(least(1.0, greatest(0.0,
        sin(radians((lat2::DOUBLE - lat1::DOUBLE) / 2)) ^ 2
        + cos(radians(lat1)) * cos(radians(lat2))
          * sin(radians(duckgl_longitude_delta(lon1, lon2) / 2)) ^ 2))))
END;

-- Return the initial compass bearing in degrees clockwise from north. Coincident and antipodal points have no unique bearing.
CREATE MACRO main.duckgl_initial_bearing(lon1, lat1, lon2, lat2) AS
(SELECT CASE WHEN isfinite(lon1::DOUBLE) AND lat1 BETWEEN -90 AND 90 AND isfinite(lon2::DOUBLE) AND lat2 BETWEEN -90 AND 90
                     AND abs(x) + abs(y) > 1e-14
                THEN (degrees(atan2(y, x)) + 360) % 360 END
 FROM (SELECT sin(radians(duckgl_longitude_delta(lon1, lon2))) * cos(radians(lat2)) AS y,
              cos(radians(lat1)) * sin(radians(lat2)) - sin(radians(lat1)) * cos(radians(lat2))
                * cos(radians(duckgl_longitude_delta(lon1, lon2))) AS x) components);

-- Project a point along a great circle by a bearing and a distance in kilometres.
CREATE MACRO main.duckgl_destination(lon_deg, lat_deg, bearing_deg, distance_km) AS
(SELECT CASE WHEN isfinite(lon_deg::DOUBLE) AND lat_deg BETWEEN -90 AND 90 AND isfinite(bearing_deg::DOUBLE)
                     AND distance_km >= 0 AND isfinite(distance_km::DOUBLE) THEN struct_pack(
    lon := duckgl_wrap_longitude(lon_deg + degrees(atan2(sin(theta) * sin(arc) * cos(phi),
                                                         cos(arc) - sin(phi) * sin(phi2)))),
    lat := degrees(phi2)) END
 FROM (SELECT *, asin(least(1.0, greatest(-1.0, sin(phi) * cos(arc)
                 + cos(phi) * sin(arc) * cos(theta)))) AS phi2
       FROM (SELECT radians(lat_deg) AS phi, radians(bearing_deg) AS theta,
                    distance_km / 6371.0088 AS arc) angles) destination);

-- Find the midpoint of the shorter great-circle arc, including a crossing of the date line.
CREATE MACRO main.duckgl_midpoint(lon1, lat1, lon2, lat2) AS
(SELECT CASE WHEN d = 0 THEN struct_pack(lon := duckgl_wrap_longitude(lon1), lat := lat1::DOUBLE)
              WHEN heading IS NOT NULL THEN duckgl_destination(lon1, lat1, heading, d / 2) END
 FROM (SELECT duckgl_distance_km(lon1, lat1, lon2, lat2) AS d,
              duckgl_initial_bearing(lon1, lat1, lon2, lat2) AS heading) path);

-- Test whether a point is inside an inclusive extent. West greater than east crosses the date line.
CREATE MACRO main.duckgl_bounds_contains(west, south, east, north, lon_deg, lat_deg) AS
CASE WHEN west BETWEEN -180 AND 180 AND east BETWEEN -180 AND 180 AND south BETWEEN -90 AND north AND north <= 90 AND isfinite(lon_deg::DOUBLE) AND lat_deg BETWEEN -90 AND 90 THEN
    lat_deg BETWEEN south AND north AND
    (west = -180 AND east = 180 OR
     ((duckgl_wrap_longitude(lon_deg) - west + 360) % 360) <= ((east - west + 360) % 360))
END;

-- Test two bounding boxes for overlap, including touching edges and wrapped extents.
CREATE MACRO main.duckgl_bounds_intersect(w1, s1, e1, n1, w2, s2, e2, n2) AS
CASE WHEN w1 BETWEEN -180 AND 180 AND e1 BETWEEN -180 AND 180 AND s1 BETWEEN -90 AND n1 AND n1 <= 90 AND w2 BETWEEN -180 AND 180 AND e2 BETWEEN -180 AND 180 AND s2 BETWEEN -90 AND n2 AND n2 <= 90 THEN
    greatest(s1, s2) <= least(n1, n2) AND
    (duckgl_bounds_contains(w1, -90, e1, 90, w2, 0) OR duckgl_bounds_contains(w2, -90, e2, 90, w1, 0))
END;

-- Find the center of a longitude/latitude extent using its stated eastward span.
CREATE MACRO main.duckgl_bounds_center(west, south, east, north) AS
CASE WHEN west BETWEEN -180 AND 180 AND east BETWEEN -180 AND 180 AND south BETWEEN -90 AND north AND north <= 90 THEN struct_pack(
    lon := CASE WHEN west = -180 AND east = 180 THEN 0.0
                ELSE duckgl_wrap_longitude(west + ((east - west + 360) % 360) / 2.0) END,
    lat := (south::DOUBLE + north) / 2) END;

-- Compute a bounding box for a spherical distance search. A cap reaching a pole covers all longitudes.
CREATE MACRO main.duckgl_radius_bounds(lon_deg, lat_deg, radius_km) AS
(SELECT CASE WHEN isfinite(lon_deg::DOUBLE) AND lat_deg BETWEEN -90 AND 90 AND radius_km >= 0 AND isfinite(radius_km::DOUBLE)
    THEN struct_pack(west := CASE WHEN polar THEN -180.0 ELSE duckgl_wrap_longitude(lon_deg - delta) END,
                     south := greatest(-90.0, lat_deg - degrees(arc)),
                     east := CASE WHEN polar THEN 180.0 ELSE duckgl_wrap_longitude(lon_deg + delta) END,
                     north := least(90.0, lat_deg + degrees(arc))) END
 FROM (SELECT *, abs(lat_deg) + degrees(arc) >= 90 AS polar,
              degrees(asin(least(1.0, greatest(0.0, sin(arc) / nullif(cos(radians(lat_deg)), 0))))) AS delta
       FROM (SELECT least(pi(), radius_km / 6371.0088) AS arc) angles) extent);

-- Locate the XYZ Web Mercator tile at zoom 0–30. Polar latitudes are clamped to Mercator's limit.
CREATE MACRO main.duckgl_tile_at(lon_deg, lat_deg, p_z) AS
(SELECT CASE WHEN isfinite(lon_deg::DOUBLE) AND lat_deg BETWEEN -90 AND 90 AND p_z BETWEEN 0 AND 30 AND p_z = trunc(p_z) THEN struct_pack(
    z := p_z::INTEGER, x := least(side - 1, floor((duckgl_wrap_longitude(lon_deg) + 180) / 360 * side))::BIGINT,
    y := greatest(0, least(side - 1, floor((1 - asinh(tan(radians(clamped))) / pi()) / 2 * side)))::BIGINT) END
 FROM (SELECT power(2, p_z) AS side, greatest(-85.0511287798066, least(85.0511287798066, lat_deg)) AS clamped) grid);

-- Return the WGS84 west, south, east and north boundaries of an XYZ tile.
CREATE MACRO main.duckgl_tile_bounds(p_z, p_x, p_y) AS
(SELECT CASE WHEN p_z BETWEEN 0 AND 30 AND p_z = trunc(p_z) AND p_x = trunc(p_x) AND p_y = trunc(p_y)
          AND p_x >= 0 AND p_y >= 0 AND p_x < power(2, p_z) AND p_y < power(2, p_z) THEN struct_pack(
    west := p_x / side * 360 - 180, south := degrees(atan(sinh(pi() * (1 - 2 * (p_y + 1.0) / side)))),
    east := (p_x + 1.0) / side * 360 - 180, north := degrees(atan(sinh(pi() * (1 - 2 * p_y / side))))) END
 FROM (SELECT power(2, p_z) AS side) grid);

-- Encode an XYZ tile as a Bing-style quadtree key. The root key is the empty string.
CREATE MACRO main.duckgl_tile_quadkey(p_z, p_x, p_y) AS
CASE WHEN p_z BETWEEN 0 AND 30 AND p_z = trunc(p_z) AND p_x = trunc(p_x) AND p_y = trunc(p_y)
          AND p_x >= 0 AND p_y >= 0 AND p_x < power(2, p_z) AND p_y < power(2, p_z) THEN (
    SELECT coalesce(string_agg((((p_x::BIGINT >> i) & 1) + 2 * ((p_y::BIGINT >> i) & 1))::VARCHAR, '' ORDER BY i DESC), '')
    FROM range(p_z::INTEGER) levels(i)) END;

-- Decode a quadtree key to XYZ. Invalid characters or more than 30 levels return NULL.
CREATE MACRO main.duckgl_quadkey_tile(quadkey) AS
CASE WHEN regexp_full_match(quadkey, '[0-3]{0,30}') THEN (
    SELECT struct_pack(z := length(quadkey)::INTEGER,
        x := coalesce(sum((digit & 1) << shift), 0)::BIGINT,
        y := coalesce(sum((digit >> 1) << shift), 0)::BIGINT)
    FROM (SELECT substr(quadkey, i, 1)::BIGINT AS digit, length(quadkey) - i AS shift
          FROM range(1, length(quadkey) + 1) positions(i)) digits) END;

-- Find a tile's ancestor at any coarser zoom.
CREATE MACRO main.duckgl_tile_ancestor(p_z, p_x, p_y, target_z) AS
CASE WHEN p_z BETWEEN 0 AND 30 AND p_z = trunc(p_z) AND p_x = trunc(p_x) AND p_y = trunc(p_y)
          AND p_x >= 0 AND p_y >= 0 AND p_x < power(2, p_z) AND p_y < power(2, p_z) AND target_z BETWEEN 0 AND p_z AND target_z = trunc(target_z)
    THEN struct_pack(z := target_z::INTEGER, x := p_x::BIGINT >> (p_z - target_z)::INTEGER,
                     y := p_y::BIGINT >> (p_z - target_z)::INTEGER) END;

-- Return four child tiles in quadkey order, northwest first.
CREATE MACRO main.duckgl_tile_children(p_z, p_x, p_y) AS
CASE WHEN p_z BETWEEN 0 AND 30 AND p_z = trunc(p_z) AND p_x = trunc(p_x) AND p_y = trunc(p_y)
          AND p_x >= 0 AND p_y >= 0 AND p_x < power(2, p_z) AND p_y < power(2, p_z) AND p_z < 30 THEN
    list_transform([0, 1, 2, 3], lambda quadrant:
        struct_pack(z := p_z::INTEGER + 1, x := p_x::BIGINT * 2 + (quadrant & 1),
                    y := p_y::BIGINT * 2 + (quadrant >> 1))) END;

-- List distinct adjacent tiles. The horizontal seam wraps and the polar edges stop.
CREATE MACRO main.duckgl_tile_neighbors(p_z, p_x, p_y) AS
CASE WHEN p_z BETWEEN 0 AND 30 AND p_z = trunc(p_z) AND p_x = trunc(p_x) AND p_y = trunc(p_y)
          AND p_x >= 0 AND p_y >= 0 AND p_x < power(2, p_z) AND p_y < power(2, p_z) THEN (
    SELECT coalesce(list(struct_pack(z := p_z::INTEGER, x := nx, y := ny) ORDER BY ny, nx), [])
    FROM (SELECT DISTINCT (p_x::BIGINT + dx + side) % side AS nx, p_y::BIGINT + dy AS ny
          FROM range(-1, 2) a(dx), range(-1, 2) b(dy),
               (SELECT power(2, p_z)::BIGINT AS side) grid
          WHERE p_y::BIGINT + dy >= 0 AND p_y::BIGINT + dy < side) neighbors
    WHERE nx <> p_x OR ny <> p_y) END;

-- Get Web Mercator ground resolution for standard 256-pixel tiles at a latitude.
CREATE MACRO main.duckgl_meters_per_pixel(lat_deg, p_z) AS
CASE WHEN abs(lat_deg) <= 85.0511287798066 AND p_z BETWEEN 0 AND 30 AND p_z = trunc(p_z) THEN
    2 * pi() * 6378137.0 * cos(radians(lat_deg)) / (256 * power(2, p_z)) END;

-- Encode an extent as GeoJSON, splitting a wrapped box into two longitude-safe polygons.
CREATE MACRO main.duckgl_bounds_geojson(west, south, east, north) AS
CASE WHEN west BETWEEN -180 AND 180 AND east BETWEEN -180 AND 180 AND south BETWEEN -90 AND north AND north <= 90 THEN
    CASE WHEN west <= east THEN concat('{"type":"Polygon","coordinates":',
        [[[west,south],[east,south],[east,north],[west,north],[west,south]]]::VARCHAR, '}')
    ELSE concat('{"type":"MultiPolygon","coordinates":',
        [[[[west,south],[180,south],[180,north],[west,north],[west,south]]],
         [[[-180,south],[east,south],[east,north],[-180,north],[-180,south]]]]::VARCHAR, '}') END END;

-- Measure a track by summing successive great-circle legs in list order. Missing or invalid vertices return NULL.
CREATE MACRO main.duckgl_track_length_km(longitudes, latitudes) AS
CASE WHEN len(longitudes) = len(latitudes) THEN (
    SELECT CASE WHEN count(*) FILTER (WHERE lon IS NULL OR lat IS NULL OR NOT isfinite(lon) OR NOT (lat BETWEEN -90 AND 90)) = 0
                THEN coalesce(sum(duckgl_distance_km(prev_lon, prev_lat, lon, lat)), 0.0) END
    FROM (SELECT lon, lat, lag(lon) OVER (ORDER BY ord) AS prev_lon, lag(lat) OVER (ORDER BY ord) AS prev_lat
          FROM (SELECT unnest(longitudes::DOUBLE[]) AS lon, unnest(latitudes::DOUBLE[]) AS lat,
                       generate_subscripts(longitudes, 1) AS ord) points) segments) END;
)ducksql";

} // namespace duckdb
