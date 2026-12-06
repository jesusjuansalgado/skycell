-- UNION, INTERSECTION, DIFFERENCE and NOT regions: STC-S in and out, the
-- constructors, the exact point test, and index use for a constant composite
-- and for stored ones.  Every indexed answer is checked against the
-- sequential scan, and the composites' own membership against the boolean
-- combination of their pieces.
CREATE EXTENSION IF NOT EXISTS skycell;
SET extra_float_digits = 0;
SELECT setseed(0.38);

-- STC-S ---------------------------------------------------------------
SELECT 'UNION ICRS (CIRCLE 10 20 1 CIRCLE 12 20 0.5 POLYGON 1 1 2 1 2 2)'::skyregion AS u;
SELECT 'INTERSECTION ICRS (CIRCLE 10 20 1 CIRCLE 10.5 20 1)'::skyregion AS i;
SELECT 'DIFFERENCE ICRS (CIRCLE 10 20 1 CIRCLE 10 20 0.5)'::skyregion AS d;
SELECT 'NOT ICRS (UNION ICRS (CIRCLE 1 2 3 NOT (CIRCLE 4 5 1)))'::skyregion AS nested;
SELECT '  union  icrs ( circle 1 2 3   circle 4 5 6 ) '::skyregion AS spacing_and_case;
-- the text form reads back as itself
SELECT r::text::skyregion::text = r::text AS roundtrip
FROM (VALUES ('UNION ICRS (CIRCLE 10 20 1 POLYGON 1 1 2 1 2 2)'::skyregion),
             ('NOT ICRS (DIFFERENCE (CIRCLE 1 2 3 INTERSECTION (CIRCLE 1 2 1 CIRCLE 1.5 2 1)))'::skyregion)) v(r);
SELECT 'UNION ICRS (CIRCLE 1 2 3) (CIRCLE 1 2 3)'::skyregion;  -- error: one pair of parentheses
SELECT 'UNION ICRS (CIRCLE 1 2 3)'::skyregion;                 -- error: one region
SELECT 'DIFFERENCE ICRS (CIRCLE 1 2 3 CIRCLE 1 2 1 CIRCLE 1 2 2)'::skyregion;  -- error: three
SELECT 'NOT ICRS (CIRCLE 1 2 3 CIRCLE 1 2 3)'::skyregion;      -- error: two
SELECT 'UNION (CIRCLE 1 2 3 CIRCLE 1 2 3)'::skyregion;         -- error: no frame
SELECT 'UNION ICRS (CIRCLE 1 2 3 CIRCLE 1 2 3'::skyregion;     -- error: unbalanced
SELECT 'UNION ICRS (CIRCLE 1 2 3 CIRCLE 1 2 3) x'::skyregion;  -- error: trailing text
SELECT 'UNION ICRS CIRCLE 1 2 3'::skyregion;                   -- error: no parentheses
-- STC-S Box: read as the polygon box() makes
SELECT 'BOX ICRS 10 20 2 1'::skyregion::text = box('ICRS', 10, 20, 2, 1)::text AS box_is_box,
       contains(point('ICRS', 10.9, 20.4), 'BOX ICRS 10 20 2 1'::skyregion) AS inside,
       contains(point('ICRS', 10, 20.6), 'BOX ICRS 10 20 2 1'::skyregion) AS above,
       region('DIFFERENCE ICRS (BOX 10 20 2 2 CIRCLE 10 20 0.5)')::text LIKE 'DIFFERENCE ICRS (POLYGON %' AS in_a_composite;
SELECT 'BOX ICRS 10 20 2'::skyregion;                          -- error: four numbers
SELECT 'BOX ICRS 10 89.5 2 2'::skyregion;                      -- error: reaches the pole
SELECT (repeat('NOT ICRS (', 33) || 'CIRCLE 1 2 3' || repeat(')', 33))::skyregion;  -- error: depth
SELECT length((repeat('NOT ICRS (', 32) || 'CIRCLE 1 2 3' || repeat(')', 32))::skyregion::text) > 0 AS depth_32_ok;

-- constructors ----------------------------------------------------------
SELECT region('DIFFERENCE ICRS (CIRCLE 10 20 1 CIRCLE 10 20 0.5)')::text
     = skycell_difference(circle('ICRS', 10, 20, 1), circle('ICRS', 10, 20, 0.5))::text AS region_is_difference,
       skycell_union(circle('ICRS', 1, 2, 3), circle('ICRS', 4, 5, 6), polygon('ICRS', 7, 8, 8, 8, 8, 9)) AS union3,
       skycell_intersection(circle('ICRS', 1, 2, 3), polygon('ICRS', 0, 0, 3, 0, 3, 3)) AS inter,
       skycell_not(circle('ICRS', 1, 2, 3)) AS complement;
SELECT skycell_union(circle('ICRS', 1, 2, 3));                       -- error: one region
SELECT skycell_union(VARIADIC ARRAY[circle('ICRS', 1, 2, 3), NULL]); -- error: NULL member
SELECT skycell_union(VARIADIC NULL::skyregion[]) IS NULL AS null_array;
SELECT region('CIRCLE ICRS 1 2 3') AS plain_stcs;

-- membership: each composite against its pieces --------------------------
CREATE TABLE cpts AS
SELECT i AS id, point('ICRS', 8 + 4 * random(), 18 + 4 * random()) AS p FROM generate_series(1, 5000) i;
CREATE TABLE cparts AS SELECT circle('ICRS', 10, 20, 1) AS a, circle('ICRS', 10.6, 20, 0.8) AS b,
                              polygon('ICRS', 9, 19, 11, 19, 10, 21.5) AS c;
SELECT bool_and(contains(p, skycell_union(a, b, c)) = (contains(p, a) | contains(p, b) | contains(p, c))) AS u_ok,
       bool_and(contains(p, skycell_intersection(a, b, c)) = (contains(p, a) & contains(p, b) & contains(p, c))) AS i_ok,
       bool_and(contains(p, skycell_difference(a, b)) = (contains(p, a) & (1 - contains(p, b)))) AS d_ok,
       bool_and(contains(p, skycell_not(c)) = 1 - contains(p, c)) AS n_ok,
       bool_and((p <@ skycell_difference(skycell_union(a, c), skycell_not(b)))
                = ((p <@ a OR p <@ c) AND p <@ b)) AS nested_ok,
       count(*) FILTER (WHERE p <@ skycell_difference(a, b)) > 0 AS d_nonempty,
       count(*) FILTER (WHERE p <@ skycell_intersection(a, b, c)) > 0 AS i_nonempty
FROM cpts, cparts;
-- an annulus: in the ring, not in the hole, not outside
SELECT contains(point('ICRS', 10, 20.75), r) AS ring, contains(point('ICRS', 10, 20), r) AS hole,
       contains(point('ICRS', 10, 21.5), r) AS outside
FROM (SELECT region('DIFFERENCE ICRS (CIRCLE 10 20 1 CIRCLE 10 20 0.5)') AS r) t;

-- region against region: from the operands where the operator decides it,
-- by refining cells otherwise; each answer here can be checked by hand
SELECT r && circle('ICRS', 50, 10, 0.3) AS hole_meets_annulus,       -- f: inside the hole
       r && circle('ICRS', 50, 10, 0.6) AS reaches_ring,             -- t
       circle('ICRS', 50, 10, 0.3) <@ skycell_not(r) AS hole_outside, -- t
       circle('ICRS', 50, 11.2, 0.2) <@ r AS in_ring,                -- t
       circle('ICRS', 50, 10.8, 0.4) <@ r AS over_hole_edge,         -- f: reaches the hole
       r <@ circle('ICRS', 50, 10, 2.01) AS inside_bigger,          -- t
       r <@ circle('ICRS', 50.1, 10, 2) AS not_inside_shifted       -- f
FROM (SELECT region('DIFFERENCE ICRS (CIRCLE 50 10 2 CIRCLE 50 10 0.5)') AS r) t;
SELECT r && circle('ICRS', 90.4, 0, 0.05) AS in_lens,                -- t
       r && circle('ICRS', 89.2, 0, 0.1) AS one_circle_only,         -- f
       circle('ICRS', 71, 0, 0.3) <@ u AS across_the_gap,            -- f: 71.0-71.5 is in neither piece
       circle('ICRS', 70.6, 0, 0.3) <@ u AS in_the_circle,           -- t
       circle('ICRS', 70.9, 0, 0.15) <@ skycell_union(u, circle('ICRS', 71.25, 0, 0.3)) AS needs_both, -- t
       1 = intersects(skycell_not(circle('ICRS', 0, 0, 10)), circle('ICRS', 0, 0, 5)) AS not_meets_inner,  -- f
       1 = contains(circle('ICRS', 40, 0, 5), skycell_not(circle('ICRS', 0, 0, 10))) AS outer_in_not,    -- t
       skycell_not(circle('ICRS', 0, 0, 10)) <@ skycell_not(circle('ICRS', 0, 0, 5)) AS nots_nest,       -- t
       r <@ r AND u <@ u AS self                                     -- t
FROM (SELECT skycell_intersection(circle('ICRS', 90, 0, 1), circle('ICRS', 90.8, 0, 1)) AS r,
             region('UNION ICRS (CIRCLE 70 0 1 POLYGON 71 -1 73 -1 72 1)') AS u) t;

-- AREA and CENTROID: exact, from the set operations where they decide it and
-- from the boundary where pieces overlap; against what is known exactly.
-- An annulus is its circles' difference; a union and an intersection add up
-- to their pieces; a lens of equal circles is centred on the great-circle
-- midpoint of their centres, by symmetry; a NOT is exact, and points the
-- other way
SELECT abs(area(r) - (area(circle('ICRS', 10, 20, 1)) - area(circle('ICRS', 10, 20, 0.5)))) / area(r) < 1e-12 AS annulus_area,
       distance(centroid(r), point('ICRS', 10, 20)) < 1e-9 AS annulus_centre
FROM (SELECT region('DIFFERENCE ICRS (CIRCLE 10 20 1 CIRCLE 10 20 0.5)') AS r) t;
SELECT abs(area(skycell_union(a, b)) + area(skycell_intersection(a, b)) - area(a) - area(b))
         / (area(a) + area(b)) < 1e-12 AS inclusion_exclusion,
       abs(area(skycell_union(p, a)) + area(skycell_intersection(p, a)) - area(p) - area(a))
         / (area(p) + area(a)) < 1e-12 AS with_a_polygon,
       distance(centroid(skycell_intersection(a, b)), point('ICRS', 10.5, 20.000701191637464)) < 1e-9 AS lens_centre,
       distance(centroid(region('DIFFERENCE ICRS (CIRCLE 10 20 1 CIRCLE 10.3 20 0.5)')), point('ICRS', 10, 20)) > 0.05 AS hole_pulls_away,
       round(area(skycell_not(a))::numeric, 6) = round((41252.961249419271 - area(a))::numeric, 6) AS not_area,
       distance(centroid(skycell_not(a)), point('ICRS', 190, -20)) < 1e-9 AS not_centre,
       abs(area(skycell_not(skycell_union(a, b))) - (41252.961249419271 - area(skycell_union(a, b)))) < 1e-9 AS not_union
FROM (SELECT circle('ICRS', 10, 20, 1) AS a, circle('ICRS', 11, 20, 1) AS b,
             polygon('ICRS', 10,19, 12,19, 12,21, 10,21) AS p) t;
-- an empty composite has area 0 and no centroid
SELECT area(skycell_intersection(circle('ICRS', 0, 0, 1), circle('ICRS', 90, 0, 1))) AS empty_area;
SELECT centroid(skycell_intersection(circle('ICRS', 0, 0, 1), circle('ICRS', 90, 0, 1)));  -- error

-- disjoint or nested pieces are measured exactly, however far apart: a row of
-- 16 detectors (0.0178 deg boxes, 0.0014 deg gaps), two boxes 10 deg apart,
-- a field less an inner mask, an intersection with an operand inside the
-- other, and two equal circles centred on the midpoint of their centres
SELECT abs(area(region('UNION ICRS (' || string_agg(format('BOX %s 0 0.0178 0.0178', 100 + k * 0.0192), ' ') || ')'))
           / (16 * area(box(100, 0, 0.0178, 0.0178))) - 1) < 1e-12 AS detector_row
FROM generate_series(0, 15) k;
SELECT abs(area(region('UNION ICRS (BOX 100 0 0.0178 0.0178 BOX 110.0178 0 0.0178 0.0178)'))
           / (2 * area(box(100, 0, 0.0178, 0.0178))) - 1) < 1e-12 AS far_apart,
       abs(area(region('DIFFERENCE ICRS (BOX 150 2.2 0.05 0.05 CIRCLE 150 2.2 0.004)'))
           / (area(box(150, 2.2, 0.05, 0.05)) - area(circle(150, 2.2, 0.004))) - 1) < 1e-12 AS masked_field,
       abs(area(region('INTERSECTION ICRS (BOX 150 2.2 0.05 0.05 CIRCLE 150 2.2 0.004)'))
           / area(circle(150, 2.2, 0.004)) - 1) < 1e-12 AS nested_intersection,
       distance(centroid(region('UNION ICRS (CIRCLE 10 20 0.1 CIRCLE 30 20 0.1)')),
                point('ICRS', 20, 20.283559454529712)) < 1e-6 AS disjoint_centre;

-- overlapping pieces are measured exactly too, from their boundary (0.60).
-- Two 0.01, 0.1 and 1 deg boxes shifted by half a side, against the polygon
-- their overlap is (its corners by clipping, outside skycell); the same
-- boxes' intersection and difference, two boxes shifted in RA only; the
-- union and intersection add up to the boxes (1e-12, where cells gave 1e-3)
SELECT s AS side, abs(area(u) / (area(a) + area(b) - area(o)) - 1) < 1e-9 AS union_exact,
       abs(area(skycell_intersection(a, b)) / area(o) - 1) < 1e-9 AS intersection_exact,
       abs(area(skycell_difference(a, b)) / (area(a) - area(o)) - 1) < 1e-9 AS difference_exact,
       abs(area(u) + area(skycell_intersection(a, b)) - area(a) - area(b)) < 1e-12 * area(a) AS adds_up
FROM (VALUES (0.01, 'POLYGON ICRS 100.00500000001905 0 100.00500000001905 0.0050000000000000001 99.999999999961923 0.0050000000190385888 100 0'),
             (0.1, 'POLYGON ICRS 100.0500000190386 0 100.0500000190386 0.050000000000000002 99.99999996192279 0.050000019038599613 100 0'),
             (1.0, 'POLYGON ICRS 100.50001903919286 0 100.50001903919286 0.50000000000000001 99.999961919439184 0.50001903967606938 100 0')) v(s, overlap),
LATERAL (SELECT box(100, 0, s, s) AS a, box(100 + s / 2, s / 2, s, s) AS b, region(overlap) AS o) q,
LATERAL (SELECT skycell_union(a, b) AS u) w;
SELECT abs(area(region('UNION ICRS (BOX 100 0 0.1 0.1 BOX 100.05 0 0.1 0.1)'))
           / (2 * area(box(100, 0, 0.1, 0.1))
              - area(region('POLYGON ICRS 100.02499999999791 -0.050000014278953109 100.0500000190386 -0.050000000000000002 '
                            '100.0500000190386 0.050000000000000002 100.02499999999791 0.050000014278953109 '
                            '99.999999980961405 0.050000000000000005 99.999999980961405 -0.050000000000000005'))) - 1) < 1e-9 AS ra_shift;
-- two 0.1 deg circles 0.05, 0.1 and 0.15 deg apart, against the spherical
-- lens (half-angle and l'Huilier formulas); the centroid of the pair is
-- midway between them, by symmetry
SELECT d AS sep, abs(area(u) / ((2 * cap - lens) * (180 / pi()) ^ 2) - 1) < 1e-9 AS union_lens,
       abs(area(skycell_intersection(circle(100, 0, 0.1), circle(100 + d, 0, 0.1)))
           / (lens * (180 / pi()) ^ 2) - 1) < 1e-9 AS lens,
       distance(centroid(u), point('ICRS', 100 + d / 2, 0)) < 1e-9 AS union_centre
FROM unnest(ARRAY[0.05, 0.1, 0.15]) d,
LATERAL (SELECT radians(0.1) AS r, radians(d) AS c, region(format('UNION ICRS (CIRCLE 100 0 0.1 CIRCLE %s 0 0.1)', 100 + d)) AS u) q,
LATERAL (SELECT (2 * r + c) / 2 AS s, 4 * pi() * sin(r / 2) ^ 2 AS cap) h,
LATERAL (SELECT 8 * sin(r / 2) ^ 2 * 2 * atan2(sqrt(sin(s - r) * sin(s - c)), sqrt(sin(s) * sin(s - r)))
                - 8 * atan(sqrt(tan(s / 2) * tan((s - r) / 2) ^ 2 * tan((s - c) / 2))) AS lens) l;
-- three overlapping beams: inclusion-exclusion with the triple overlap; a
-- tiling of four boxes sharing edges is their sum; a tile less a mask
-- straddling its edge is the tile less their overlap
SELECT abs(area(region('UNION ICRS (CIRCLE 10 20 0.05 CIRCLE 10.08 20 0.05 CIRCLE 10.04 20.07 0.05)'))
           - (3 * area(circle(10, 20, 0.05))
              - area(region('INTERSECTION ICRS (CIRCLE 10 20 0.05 CIRCLE 10.08 20 0.05)'))
              - area(region('INTERSECTION ICRS (CIRCLE 10 20 0.05 CIRCLE 10.04 20.07 0.05)'))
              - area(region('INTERSECTION ICRS (CIRCLE 10.08 20 0.05 CIRCLE 10.04 20.07 0.05)'))
              + area(region('INTERSECTION ICRS (CIRCLE 10 20 0.05 CIRCLE 10.08 20 0.05 CIRCLE 10.04 20.07 0.05)'))))
       < 1e-12 * area(circle(10, 20, 0.05)) AS beams,
       abs(area(region('UNION ICRS (POLYGON 50 10 50.1 10 50.1 10.1 50 10.1 POLYGON 50.1 10 50.2 10 50.2 10.1 50.1 10.1 '
                       'POLYGON 50 10.1 50.1 10.1 50.1 10.2 50 10.2 POLYGON 50.1 10.1 50.2 10.1 50.2 10.2 50.1 10.2)'))
           / (area(polygon('ICRS', 50,10, 50.1,10, 50.1,10.1, 50,10.1)) + area(polygon('ICRS', 50.1,10, 50.2,10, 50.2,10.1, 50.1,10.1))
              + area(polygon('ICRS', 50,10.1, 50.1,10.1, 50.1,10.2, 50,10.2)) + area(polygon('ICRS', 50.1,10.1, 50.2,10.1, 50.2,10.2, 50.1,10.2))) - 1)
       < 1e-12 AS tiling,
       abs(area(region('DIFFERENCE ICRS (POLYGON 50 10 50.1 10 50.1 10.1 50 10.1 POLYGON 50.05 10.02 50.15 10.02 50.15 10.05 50.05 10.05)'))
           / (area(polygon('ICRS', 50,10, 50.1,10, 50.1,10.1, 50,10.1))
              - area(region('INTERSECTION ICRS (POLYGON 50 10 50.1 10 50.1 10.1 50 10.1 POLYGON 50.05 10.02 50.15 10.02 50.15 10.05 50.05 10.05)'))) - 1)
       < 1e-12 AS straddling_mask;
-- a MOC among the pieces still goes over cells, its boundary cells sampled
-- anywhere in them, not at their centres: within 2e-4 for a box edge along
-- a row of cell centres too
SELECT abs(area(skycell_union(b, m)) + area(skycell_intersection(b, m)) - area(b) - area(m))
         / area(b) < 2e-4 AS moc_adds_up
FROM (SELECT box(100, 0, 0.1, 0.1) AS b,
             skycell_moc_region(skycell_moc(box(100.05, 0.05, 0.1, 0.1), 12)) AS m) t;

-- a constant composite on the catalogue index -------------------------
CREATE TABLE ccat AS
SELECT i AS id, ra, dec, skycell_point(ra, dec) AS pos FROM (
  SELECT i, CASE WHEN i % 2 = 0 THEN 6 + 8 * random() ELSE 360 * random() END AS ra,
            CASE WHEN i % 2 = 0 THEN 16 + 8 * random() ELSE degrees(asin(2 * random() - 1)) END AS dec
  FROM generate_series(1, 100000) i) s;
CREATE INDEX ccat_pos ON ccat (skycell_cell(pos));
-- statistics fixed for the test: plan checks below are cost-based, so
-- ANALYZE reads every row (a sample larger than the table) and autovacuum
-- leaves them alone
ALTER INDEX ccat_pos ALTER COLUMN 1 SET STATISTICS 10000;
ALTER TABLE ccat SET (autovacuum_enabled = off);
ANALYZE ccat;

CREATE TABLE cregs(name text, r skyregion);
INSERT INTO cregs VALUES
  ('annulus',      region('DIFFERENCE ICRS (CIRCLE 10 20 2 CIRCLE 10 20 1)')),
  ('two circles',  region('UNION ICRS (CIRCLE 8 18 1 CIRCLE 12 22 1.5)')),
  ('lens',         region('INTERSECTION ICRS (CIRCLE 10 20 2 CIRCLE 11.5 20 2)')),
  ('box less U',   skycell_difference(box('ICRS', 10, 20, 6, 6),
                     polygon('ICRS', 8,18, 12,18, 12,22, 11,22, 11,19, 9,19, 9,22, 8,22))),
  ('three-way',    region('INTERSECTION ICRS (CIRCLE 10 20 3 NOT (CIRCLE 9 19 1) POLYGON 6 16 14 16 10 24)')),
  ('not a cap',    region('NOT ICRS (CIRCLE 10 20 60)')),
  ('nested',       region('UNION ICRS (DIFFERENCE (CIRCLE 10 20 3 CIRCLE 10 20 2) INTERSECTION (CIRCLE 10 20 1 NOT (CIRCLE 10 20 0.3)))')),
  ('empty',        region('INTERSECTION ICRS (CIRCLE 0 0 1 CIRCLE 90 0 1)'));

CREATE FUNCTION comp_plan_uses_index(q text) RETURNS bool LANGUAGE plpgsql AS $$
DECLARE l text; found bool := false;
BEGIN
  FOR l IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
    IF l ~ 'Index (Only )?Scan|Bitmap Index Scan|SkycellCone' THEN found := true; END IF;
  END LOOP;
  RETURN found;
END $$;

CREATE FUNCTION comp_counts(reg skyregion, OUT idx text, OUT seq text, OUT exact text, OUT indexed bool)
LANGUAGE plpgsql AS $$
DECLARE q text := format('SELECT count(*) || '':'' || coalesce(sum(id), 0) FROM ccat WHERE pos <@ %L::skyregion', reg::text);
BEGIN
  EXECUTE format('SELECT count(*) || '':'' || coalesce(sum(id), 0) FROM ccat WHERE skycell_in_region(pos, %L::skyregion)', reg::text) INTO exact;
  SET LOCAL enable_seqscan = off;
  EXECUTE q INTO idx;
  indexed := comp_plan_uses_index(q);
  SET LOCAL enable_seqscan = on;
  SET LOCAL enable_indexscan = off;
  SET LOCAL enable_bitmapscan = off;
  EXECUTE q INTO seq;
END $$;
-- (an empty composite needs no index: the planner folds it to false)
SELECT name, c.idx = c.seq AND c.idx = c.exact AS agree, split_part(c.seq, ':', 1)::int > 0 AS nonempty, c.indexed
FROM cregs, comp_counts(r) c ORDER BY name;
-- the ADQL spelling too
SELECT count(*) = (SELECT count(*) FROM ccat, cregs WHERE name = 'annulus' AND skycell_in_region(pos, r)) AS adql_agrees
FROM ccat WHERE contains(pos, region('DIFFERENCE ICRS (CIRCLE 10 20 2 CIRCLE 10 20 1)')) = 1;

-- which plan: a top-level composite goes to the custom scan (0.39), over its
-- covering's ranges, as a cone does, from a skypos column or from ra and dec;
-- under an OR with other regions of the same position it is folded with them
-- (0.53); with the custom scan off it keeps the range rewrite.  Every plan must
-- give the rows of the exact tests, joined as written (no fold, no index).
CREATE INDEX ccat_radec ON ccat (skycell_ang2cell(ra, dec));
ALTER INDEX ccat_radec ALTER COLUMN 1 SET STATISTICS 10000;
ANALYZE ccat;
CREATE FUNCTION comp_plan_kind(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE l text;
BEGIN
  SET LOCAL enable_seqscan = off;   -- the patch is dense: compare index plans only
  FOR l IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
    IF l ~ 'SkycellCone' THEN RETURN 'custom scan'; END IF;
    IF l ~ 'Bitmap Index Scan|Index Scan|Index Only Scan' THEN RETURN 'range rewrite'; END IF;
  END LOOP;
  RETURN 'other';
END $$;
CREATE FUNCTION comp_plan_rows(q text, OUT kind text, OUT agree bool) LANGUAGE plpgsql AS $$
DECLARE n bigint; m bigint;
BEGIN
  kind := comp_plan_kind(q);
  EXECUTE q INTO n;
  SET LOCAL enable_indexscan = off;
  SET LOCAL enable_bitmapscan = off;
  SET LOCAL skycell.custom_scan = off;
  SET LOCAL skycell.fold_regions = off;
  EXECUTE q INTO m;
  agree := n = m;
  -- SET LOCAL lasts to the end of the statement's transaction, which runs
  -- every row of the query calling this: restore for the next one
  SET LOCAL enable_indexscan = on;
  SET LOCAL enable_bitmapscan = on;
  SET LOCAL skycell.custom_scan = on;
  SET LOCAL skycell.fold_regions = on;
END $$;
SELECT name, (comp_plan_rows(q)).* FROM (VALUES
  ('pos <@ union',        'SELECT count(*) FROM ccat WHERE pos <@ region(''UNION ICRS (CIRCLE 8 18 1 CIRCLE 12 22 1.5)'')'),
  ('ADQL annulus',        'SELECT count(*) FROM ccat WHERE CONTAINS(POINT(''ICRS'', ra, dec), REGION(''DIFFERENCE ICRS (CIRCLE 10 20 2 CIRCLE 10 20 1)'')) = 1'),
  ('region @> pos, NOT',  'SELECT count(*) FROM ccat WHERE region(''NOT ICRS (CIRCLE 10 20 60)'') @> pos'),
  ('with another term',   'SELECT count(*) FROM ccat WHERE id % 2 = 0 AND pos <@ region(''INTERSECTION ICRS (CIRCLE 10 20 2 CIRCLE 11.5 20 2)'')'),
  ('under an OR',         'SELECT count(*) FROM ccat WHERE pos <@ region(''UNION ICRS (CIRCLE 8 18 1 CIRCLE 12 22 1.5)'') OR pos <@ circle(''ICRS'', 200, -30, 1)')
) v(name, q) ORDER BY name;
SET skycell.custom_scan = off;
SELECT comp_plan_kind('SELECT count(*) FROM ccat WHERE pos <@ region(''UNION ICRS (CIRCLE 8 18 1 CIRCLE 12 22 1.5)'')') AS custom_scan_off;
RESET skycell.custom_scan;

-- booleans of constant regions on one position, folded into one composite
-- (0.53): OR to a union, AND to an intersection, AND NOT to a difference,
-- ADQL's = 1 and = 0, nested; not across two positions, nor an OR holding a
-- term on something else; and each as written with the fold off
SELECT name, (comp_plan_rows(q)).* FROM (VALUES
  ('OR of two',           'SELECT count(*) FROM ccat WHERE pos <@ circle(''ICRS'', 8, 18, 1) OR pos <@ circle(''ICRS'', 12, 22, 1.5)'),
  ('OR of three, ADQL',   'SELECT count(*) FROM ccat WHERE CONTAINS(POINT(''ICRS'', ra, dec), CIRCLE(''ICRS'', 8, 18, 1)) = 1 OR CONTAINS(POINT(''ICRS'', ra, dec), BOX(''ICRS'', 12, 22, 2, 1)) = 1 OR CONTAINS(POINT(''ICRS'', ra, dec), CIRCLE(''ICRS'', 10, 20, 0.5)) = 1'),
  ('AND of two',          'SELECT count(*) FROM ccat WHERE pos <@ circle(''ICRS'', 10, 20, 2) AND pos <@ circle(''ICRS'', 11.5, 20, 2)'),
  ('AND NOT',             'SELECT count(*) FROM ccat WHERE pos <@ circle(''ICRS'', 10, 20, 2) AND NOT pos <@ circle(''ICRS'', 10, 20, 1)'),
  ('ADQL = 0',            'SELECT count(*) FROM ccat WHERE CONTAINS(POINT(''ICRS'', ra, dec), CIRCLE(''ICRS'', 10, 20, 2)) = 1 AND CONTAINS(POINT(''ICRS'', ra, dec), CIRCLE(''ICRS'', 10, 20, 1)) = 0'),
  ('nested',              'SELECT count(*) FROM ccat WHERE (pos <@ circle(''ICRS'', 8, 18, 1.5) OR circle(''ICRS'', 12, 22, 1.5) @> pos) AND NOT pos <@ box(''ICRS'', 10, 20, 8, 0.5) AND id % 3 > 0'),
  ('OR with NOT',         'SELECT count(*) FROM ccat WHERE pos <@ circle(''ICRS'', 10, 20, 1) OR NOT pos <@ circle(''ICRS'', 10, 20, 170)'),
  ('two positions',       'SELECT count(*) FROM ccat WHERE pos <@ circle(''ICRS'', 8, 18, 1) OR point(''ICRS'', ra, dec) <@ circle(''ICRS'', 12, 22, 1.5)'),
  ('OR another term',     'SELECT count(*) FROM ccat WHERE pos <@ circle(''ICRS'', 8, 18, 1) OR pos <@ circle(''ICRS'', 12, 22, 1.5) OR id = 7')
) v(name, q) ORDER BY name;
SET skycell.fold_regions = off;
SELECT comp_plan_kind('SELECT count(*) FROM ccat WHERE pos <@ circle(''ICRS'', 8, 18, 1) OR pos <@ circle(''ICRS'', 12, 22, 1.5)') AS fold_off;
RESET skycell.fold_regions;
-- the first query of a session, planned before the library is loaded, which
-- the planner hook therefore misses: folded all the same (0.54)
\c -
DO $$
DECLARE l text; folded bool := false;
BEGIN
  FOR l IN EXECUTE 'EXPLAIN (COSTS OFF) SELECT count(*) FROM ccat
                    WHERE pos <@ circle(''ICRS'', 8, 18, 1) OR pos <@ circle(''ICRS'', 12, 22, 1.5)' LOOP
    IF l ~ 'UNION ICRS' AND l ~ 'skycell_region_scan' THEN folded := true; END IF;
  END LOOP;
  RAISE NOTICE 'first query folded: %', folded;
END $$;
-- a new session: seeded again, so that the random regions below are the same
-- on every run
SELECT setseed(0.39);
SET extra_float_digits = 0;
-- the folded region, as the plan shows it
EXPLAIN (COSTS OFF) SELECT count(*) FROM ccat
WHERE pos <@ circle('ICRS', 10, 20, 2) AND NOT pos <@ circle('ICRS', 10, 20, 1) AND NOT pos <@ circle('ICRS', 11, 20, 0.3);

-- random booleans of circles and boxes, two or three deep, against the same
-- tests joined as written
CREATE FUNCTION rand_leaf_sql(p text) RETURNS text LANGUAGE sql VOLATILE AS $$
  SELECT CASE WHEN random() < 0.6
    THEN format('%s <@ circle(''ICRS'', %s, %s, %s)', p, round((6 + 8 * random())::numeric, 3), round((16 + 8 * random())::numeric, 3), round((0.2 + 2 * random())::numeric, 3))
    ELSE format('%s <@ box(''ICRS'', %s, %s, %s, %s)', p, round((6 + 8 * random())::numeric, 3), round((16 + 8 * random())::numeric, 3), round((0.5 + 3 * random())::numeric, 3), round((0.5 + 3 * random())::numeric, 3)) END $$;
CREATE FUNCTION rand_bool_sql(p text, depth int) RETURNS text LANGUAGE plpgsql VOLATILE AS $$
DECLARE k float8 := random();
BEGIN
  IF depth = 0 OR k < 0.2 THEN RETURN rand_leaf_sql(p); END IF;
  IF k < 0.5 THEN RETURN '(' || rand_bool_sql(p, depth - 1) || ' OR ' || rand_bool_sql(p, depth - 1) || ')'; END IF;
  IF k < 0.8 THEN RETURN '(' || rand_bool_sql(p, depth - 1) || ' AND ' || rand_bool_sql(p, depth - 1) || ')'; END IF;
  RETURN '(NOT ' || rand_bool_sql(p, depth - 1) || ')';
END $$;
SELECT count(*) AS booleans, count(*) FILTER (WHERE (comp_plan_rows(q)).agree) AS agree
FROM (SELECT format('SELECT count(*) FROM ccat WHERE %s', rand_bool_sql(CASE WHEN i % 2 = 0 THEN 'pos' ELSE 'point(''ICRS'', ra, dec)' END, 2 + i % 2)) q
      FROM generate_series(1, 60) i) t;
DROP FUNCTION rand_bool_sql(text, int), rand_leaf_sql(text);
DROP FUNCTION comp_plan_rows(text), comp_plan_kind(text);
DROP INDEX ccat_radec;

-- coverings keep every row, for many random composites
CREATE FUNCTION rand_leaf() RETURNS skyregion LANGUAGE sql VOLATILE AS $$
  SELECT CASE WHEN random() < 0.6 THEN circle('ICRS', 6 + 8 * random(), 16 + 8 * random(), 0.2 + 2 * random())
              ELSE box('ICRS', 6 + 8 * random(), 16 + 8 * random(), 0.5 + 3 * random(), 0.5 + 3 * random()) END $$;
CREATE FUNCTION rand_region(depth int) RETURNS skyregion LANGUAGE plpgsql VOLATILE AS $$
DECLARE k float8 := random();
BEGIN
  IF depth = 0 OR k < 0.25 THEN RETURN rand_leaf(); END IF;
  IF k < 0.45 THEN RETURN skycell_union(rand_region(depth - 1), rand_region(depth - 1)); END IF;
  IF k < 0.65 THEN RETURN skycell_intersection(rand_region(depth - 1), rand_region(depth - 1)); END IF;
  IF k < 0.85 THEN RETURN skycell_difference(rand_region(depth - 1), rand_region(depth - 1)); END IF;
  RETURN skycell_not(rand_region(depth - 1));
END $$;
CREATE TABLE crand AS SELECT i AS n, rand_region(3) AS r FROM generate_series(1, 40) i;
SELECT count(*) AS composites, count(*) FILTER (WHERE c.idx = c.seq AND c.idx = c.exact) AS agree,
       count(*) FILTER (WHERE split_part(c.seq, ':', 1)::int > 0) > 20 AS mostly_nonempty
FROM crand, comp_counts(r) c;

-- stored composites under each region index ------------------------------
CREATE TABLE cstore AS
SELECT n AS fid, r FROM crand
UNION ALL SELECT 100 + n, rand_leaf() FROM generate_series(1, 40) n
UNION ALL SELECT 200 + row_number() OVER (), r FROM cregs WHERE name <> 'empty';
CREATE TABLE cprobe AS
SELECT i AS pid, point('ICRS', 6 + 8 * random(), 16 + 8 * random()) AS p FROM generate_series(1, 300) i
UNION ALL SELECT 1000 + i, point('ICRS', 360 * random(), degrees(asin(2 * random() - 1))) FROM generate_series(1, 100) i;
ANALYZE cprobe;
-- regions to compare the stored ones with: cones, polygons and composites
CREATE TABLE cquery AS
SELECT i AS qid, CASE i % 3 WHEN 0 THEN rand_leaf() ELSE rand_region(2) END AS q FROM generate_series(1, 20) i;

CREATE FUNCTION store_counts(OUT name text, OUT idx text, OUT seq text) RETURNS SETOF record
LANGUAGE plpgsql AS $$
DECLARE q text;
BEGIN
  FOR name, q IN VALUES
    ('point join', 'SELECT count(*) || '':'' || coalesce(sum(fid * 10000 + pid), 0) FROM cprobe JOIN cstore ON r @> p'),
    ('one point',  'SELECT count(*) || '':'' || coalesce(sum(fid), 0) FROM cstore WHERE r @> point(''ICRS'', 10, 20)'),
    ('ADQL',       'SELECT count(*) || '':'' || coalesce(sum(fid), 0) FROM cstore WHERE contains(point(''ICRS'', 10.5, 19.5), r) = 1'),
    ('correlated', 'SELECT sum((SELECT count(*) FROM cstore WHERE r @> pr.p)) || '''' FROM cprobe pr'),
    ('overlap',    'SELECT count(*) || '':'' || coalesce(sum(fid * 100 + qid), 0) FROM cquery JOIN cstore ON r && q'),
    ('holds',      'SELECT count(*) || '':'' || coalesce(sum(fid * 100 + qid), 0) FROM cquery JOIN cstore ON r @> q'),
    ('inside',     'SELECT count(*) || '':'' || coalesce(sum(fid * 100 + qid), 0) FROM cquery JOIN cstore ON r <@ q'),
    ('ADQL meets', 'SELECT count(*) || '':'' || coalesce(sum(fid), 0) FROM cstore WHERE 1 = intersects(r, region(''DIFFERENCE ICRS (CIRCLE 10 20 3 CIRCLE 10 20 1)''))'),
    ('ADQL in',    'SELECT count(*) || '':'' || coalesce(sum(fid), 0) FROM cstore WHERE 1 = contains(r, circle(''ICRS'', 10, 20, 3))')
  LOOP
    SET LOCAL enable_seqscan = off;
    SET LOCAL enable_indexscan = on;
    SET LOCAL enable_bitmapscan = on;
    SET LOCAL enable_hashjoin = off;
    SET LOCAL enable_mergejoin = off;
    EXECUTE q INTO idx;
    SET LOCAL enable_seqscan = on;
    SET LOCAL enable_indexscan = off;
    SET LOCAL enable_bitmapscan = off;
    EXECUTE q INTO seq;
    RETURN NEXT;
  END LOOP;
END $$;

CREATE INDEX cstore_r ON cstore USING gist (r);
ANALYZE cstore;
SELECT 'gist' AS idx, name, idx = seq AS agree, split_part(seq, ':', 1)::bigint > 0 AS nonempty
FROM store_counts() ORDER BY name;
DROP INDEX cstore_r;
CREATE INDEX cstore_box4 ON cstore USING gist (r skyregion_box4_gist_ops);
SELECT 'box4' AS idx, name, idx = seq AS agree FROM store_counts() ORDER BY name;
DROP INDEX cstore_box4;
CREATE INDEX cstore_moc ON cstore USING gin (skycell_region_moc(r));
ANALYZE cstore;
SELECT 'moc' AS idx, name, idx = seq AS agree FROM store_counts() ORDER BY name;
-- stored regions against each other, every pair: overlap is symmetric, and
-- each region holds and meets itself unless it is empty (a random
-- intersection or difference can be; an empty region holds nothing, is held
-- by nothing and meets nothing, as PostGIS has it)
SELECT count(*) FILTER (WHERE (a.r && b.r) <> (b.r && a.r)) AS asymmetric,
       count(*) FILTER (WHERE a.fid = b.fid AND NOT (a.r @> b.r AND a.r && b.r)
                        AND EXISTS (SELECT 1 FROM ccat WHERE skycell_in_region(pos, a.r))) AS nonempty_self_fails,
       count(*) FILTER (WHERE a.fid = b.fid AND (a.r @> b.r OR a.r && b.r)
                        AND NOT EXISTS (SELECT 1 FROM ccat WHERE skycell_in_region(pos, a.r))) AS empty_self_holds,
       count(*) FILTER (WHERE a.r && b.r) > count(*) FILTER (WHERE a.fid = b.fid) AS some_meet
FROM cstore a, cstore b;

-- a stored region from another table against the catalogue: the sources
-- inside a few footprints, each outer row's region covered as the scan runs
-- (0.54), from a skypos column and from ra and dec, from a skyregion column
-- and from STC-S text read with REGION(), on an inner and an outer join, a
-- NULL footprint included: the rows of the exact test with no index at all
CREATE INDEX ccat_radec ON ccat (skycell_ang2cell(ra, dec));
ALTER INDEX ccat_radec ALTER COLUMN 1 SET STATISTICS 10000;
ANALYZE ccat;
CREATE TABLE cstore_txt AS SELECT fid, r::text AS r FROM cstore;
INSERT INTO cstore_txt VALUES (999, NULL);
INSERT INTO cstore VALUES (999, NULL);
ALTER TABLE cstore SET (autovacuum_enabled = off);
ALTER TABLE cstore_txt SET (autovacuum_enabled = off);
ANALYZE cstore; ANALYZE cstore_txt;
CREATE FUNCTION cjoin(q text, OUT custom bool, OUT agree bool) LANGUAGE plpgsql AS $$
DECLARE a text; b text; l text;
BEGIN
  custom := false;
  FOR l IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
    IF l ~ 'SkycellCone' THEN custom := true; END IF;
  END LOOP;
  EXECUTE format('SELECT md5(string_agg(x::text, '','' ORDER BY x::text)) FROM (%s) x', q) INTO a;
  SET LOCAL skycell.custom_scan = off;
  SET LOCAL enable_indexscan = off;
  SET LOCAL enable_bitmapscan = off;
  EXECUTE format('SELECT md5(string_agg(x::text, '','' ORDER BY x::text)) FROM (%s) x', q) INTO b;
  SET LOCAL skycell.custom_scan = on;
  SET LOCAL enable_indexscan = on;
  SET LOCAL enable_bitmapscan = on;
  agree := a IS NOT DISTINCT FROM b;
END $$;
SELECT name, (cjoin(q)).* FROM (VALUES
  ('skypos column',  'SELECT f.fid, c.id FROM cstore f JOIN ccat c ON c.pos <@ f.r WHERE f.fid IN (101, 102, 103, 201, 999)'),
  ('ra, dec, ADQL',  'SELECT f.fid, c.id FROM cstore f JOIN ccat c ON CONTAINS(POINT(''ICRS'', c.ra, c.dec), f.r) = 1 WHERE f.fid IN (104, 105, 202)'),
  ('STC-S text',     'SELECT f.fid, c.id FROM cstore_txt f JOIN ccat c ON CONTAINS(POINT(''ICRS'', c.ra, c.dec), REGION(f.r)) = 1 WHERE f.fid IN (106, 203, 999)'),
  ('outer join',     'SELECT f.fid, count(c.id) FROM cstore f LEFT JOIN ccat c ON c.pos <@ f.r WHERE f.fid IN (107, 204, 999) GROUP BY 1'),
  ('with condition', 'SELECT f.fid, c.id FROM cstore f JOIN ccat c ON c.pos <@ f.r AND c.id > 50000 WHERE f.fid IN (108, 205)')
) v(name, q) ORDER BY name;
DROP FUNCTION cjoin(text);
DROP TABLE cstore_txt;
DROP INDEX ccat_radec;

DROP TABLE cpts, cparts, ccat, cregs, crand, cstore, cprobe, cquery;
DROP FUNCTION store_counts(), comp_counts(skyregion), comp_plan_uses_index(text),
              rand_region(int), rand_leaf();
