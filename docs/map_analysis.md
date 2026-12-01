# Map coordinates, tiles and tracks

Load `duckgl` to use these SQL macros. Coordinates are longitude first, in degrees. Extents use inclusive edges. Distance functions use a sphere with mean radius 6371.0088 km. XYZ tile functions accept integer zoom levels from 0 through 30.

### duckgl_wrap_longitude

Wrap a longitude into the half-open interval from −180° to 180°.

```sql
SELECT duckgl_wrap_longitude(541);
```

### duckgl_longitude_delta

Return the shortest signed eastward change in longitude. A half-turn gives −180°.

```sql
SELECT duckgl_longitude_delta(179, -179);
```

### duckgl_distance_km

Measure great-circle distance in kilometres on a sphere of mean radius 6371.0088 km.

```sql
SELECT duckgl_distance_km(179, 0, -179, 0);
```

### duckgl_initial_bearing

Return the initial compass bearing in degrees clockwise from north. Coincident and antipodal points have no unique bearing.

```sql
SELECT duckgl_initial_bearing(10, 0, 11, 0);
```

### duckgl_destination

Project a point along a great circle by a bearing and a distance in kilometres.

```sql
SELECT duckgl_destination(179, 0, 90, 222.39016);
```

### duckgl_midpoint

Find the midpoint of the shorter great-circle arc, including a crossing of the date line.

```sql
SELECT duckgl_midpoint(179, 0, -179, 0);
```

### duckgl_bounds_contains

Test whether a point is inside an inclusive extent. West greater than east crosses the date line.

```sql
SELECT duckgl_bounds_contains(170, -10, -170, 10, 179, 0);
```

### duckgl_bounds_intersect

Test two bounding boxes for overlap, including touching edges and wrapped extents.

```sql
SELECT duckgl_bounds_intersect(170, -5, -170, 5, -180, 0, -175, 10);
```

### duckgl_bounds_center

Find the center of a longitude/latitude extent using its stated eastward span.

```sql
SELECT duckgl_bounds_center(160, 10, -170, 20);
```

### duckgl_radius_bounds

Compute a bounding box for a spherical distance search. A cap reaching a pole covers all longitudes.

```sql
SELECT duckgl_radius_bounds(179, 89, 250);
```

### duckgl_tile_at

Locate the XYZ Web Mercator tile at zoom 0–30. Polar latitudes are clamped to Mercator's limit.

```sql
SELECT duckgl_tile_at(0, 0, 2);
```

### duckgl_tile_bounds

Return the WGS84 west, south, east and north boundaries of an XYZ tile.

```sql
SELECT duckgl_tile_bounds(1, 1, 1);
```

### duckgl_tile_quadkey

Encode an XYZ tile as a Bing-style quadtree key. The root key is the empty string.

```sql
SELECT duckgl_tile_quadkey(3, 3, 5);
```

### duckgl_quadkey_tile

Decode a quadtree key to XYZ. Invalid characters or more than 30 levels return NULL.

```sql
SELECT duckgl_quadkey_tile('213');
```

### duckgl_tile_ancestor

Find a tile's ancestor at any coarser zoom.

```sql
SELECT duckgl_tile_ancestor(3, 3, 5, 1);
```

### duckgl_tile_children

Return four child tiles in quadkey order, northwest first.

```sql
SELECT duckgl_tile_children(1, 1, 0);
```

### duckgl_tile_neighbors

List distinct adjacent tiles. The horizontal seam wraps and the polar edges stop.

```sql
SELECT duckgl_tile_neighbors(1, 0, 0);
```

### duckgl_meters_per_pixel

Get Web Mercator ground resolution for standard 256-pixel tiles at a latitude.

```sql
SELECT duckgl_meters_per_pixel(0, 0);
```

### duckgl_bounds_geojson

Return GeoJSON text for an extent. A wrapped box produces two polygons split at the antimeridian.

```sql
SELECT duckgl_bounds_geojson(170, -10, -170, 10);
```

### duckgl_track_length_km

Measure a track by summing successive great-circle legs in list order. Missing or invalid vertices return NULL.

```sql
SELECT duckgl_track_length_km([179,-179,-178], [0,0,0]);
```
