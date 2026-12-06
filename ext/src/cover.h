/*
 * cover.h -- cost-based HEALPix coverings of sky regions.
 *
 * A covering is a sorted list of disjoint order-29 pixel ranges [lo, hi]
 * whose union contains the region.  Unlike a fixed-depth covering, the
 * refinement is driven by a cost model:
 *
 *     cost = n_ranges * range_cost + expected_false_positive_rows
 *
 * where expected rows come from a density model -- normally the histogram
 * PostgreSQL's ANALYZE keeps for the cell column.  Because HEALPix is equal
 * area and nested, a histogram of order-29 cell ids *is* a sky density map:
 * rows between two bounds divided by (hi - lo) * pixel_area.
 *
 * Pure C: no PostgreSQL dependencies (allocation via sc_alloc.h).
 */
#ifndef SKYCELL_COVER_H
#define SKYCELL_COVER_H

#include <stdbool.h>
#include <math.h>

#include "healpix.h"

typedef enum
{
	SC_OUT = 0,
	SC_PARTIAL = 1,
	SC_IN = 2
} sc_class;

typedef enum
{
	SC_REGION_CONE = 1,
	SC_REGION_POLY = 2,
	/* composites, of the regions in kids[] (STC-S Union, Intersection, ...) */
	SC_REGION_UNION = 3,		/* two or more */
	SC_REGION_INTERSECTION = 4, /* two or more */
	SC_REGION_DIFFERENCE = 5,	/* kids[0] less kids[1] */
	SC_REGION_NOT = 6,			/* the sky less kids[0] */
	SC_REGION_MOC = 7			/* a set of HEALPix cells (IVOA MOC) */
} sc_region_kind;

#define SC_REGION_IS_COMPOSITE(r) ((r)->kind >= SC_REGION_UNION && (r)->kind <= SC_REGION_NOT)
#define SC_REGION_IS_MOC(r) ((r)->kind == SC_REGION_MOC)

typedef struct sc_region
{
	sc_region_kind kind;
	double		area;			/* steradians */

	/* cone */
	sc_vec3		center;
	double		radius;			/* radians */
	int64_t		center_pix;		/* the centre's order-29 cell (containment test) */
	double		out_c2[SC_MAX_ORDER + 1];	/* chord^2 beyond which a cell is OUT */
	double		in_c2[SC_MAX_ORDER + 1];	/* chord^2 below which a cell is IN */
	uint32_t	filled;			/* bit k set once out_c2[k]/in_c2[k] are computed
								 * (sc_region_classify_cap() fills them lazily, on
								 * first use at that order -- see cover.c) */

	/*
	 * polygon: vertices CCW, unit edge normals.  For a convex polygon the
	 * interior is n.p >= 0 for every edge.  For a non-convex one (nparts > 0)
	 * v[]/n[] are the boundary ring alone, and the interior is the union of
	 * parts[], convex polygons cut from it in the gnomonic plane tangent at
	 * frame[0] (axes frame[1], frame[2]).  See sc_region_poly() in cover.c.
	 */
	int			nv;
	sc_vec3    *v;
	sc_vec3    *n;
	double		sin_rho[SC_MAX_ORDER + 1];
	int			nparts;
	struct sc_region *parts;
	sc_vec3		frame[3];

	/*
	 * composite: the regions combined.  area is an estimate -- exact for
	 * NOT, an upper bound otherwise -- for the covering's cost model only.
	 */
	int			nkids;
	struct sc_region *kids;

	/*
	 * MOC: sorted, disjoint, non-adjacent order-29 cell ranges [mlo, mhi];
	 * area exact; center/radius an enclosing cap (radius < 0 when empty);
	 * moc_order the order of its finest cell.  A point is in it when the
	 * order-29 cell holding the point is.
	 */
	int			nmoc;
	int64_t    *mlo;
	int64_t    *mhi;
	int			moc_order;
	bool		moc_balanced;	/* no centre of area: balanced about the sphere's */
} sc_region;

typedef struct sc_density
{
	double		ntotal;			/* rows in the table */
	int			nbounds;		/* histogram bounds (0 or 1 = uniform) */
	const int64_t *bounds;		/* sorted order-29 cell ids */

	/*
	 * Pages in the table.  The covering does not use it; it is carried for the
	 * caller's cost model (auto_range_cost() in skycell.c).  Last in the struct
	 * so that positional initialisers elsewhere keep their meaning.
	 */
	double		relpages;

	/*
	 * Optional multi-order count map: the rows actually counted in each of a
	 * set of disjoint cells, finer where the sky is crowded.  When present it
	 * replaces the histogram, which cannot see a cluster smaller than one of
	 * its buckets -- an equi-depth histogram narrows its buckets in a dense
	 * region, so interpolating inside one is scale invariant and no statistics
	 * target fixes it.  Built by skycell_density_build(); cells are sorted by
	 * lo and do not overlap.
	 */
	int			nmap;
	const int64_t *map_lo;
	const int64_t *map_hi;
	const double *map_n;
	double		map_total;		/* rows the map accounts for */
} sc_density;

typedef struct sc_cover_params
{
	int			max_order;		/* deepest order to refine to */
	int			max_ranges;		/* hard cap on output ranges */
	double		range_cost;		/* cost of one extra index range, in rows */
	double		split_cost;		/* cost of examining 4 children, in rows */
	int			max_steps;		/* cap on cell classifications */

	/*
	 * Cost charged per cell examined by the order-probe loop (skycell.
	 * probe_orders), in rows.  Kept separate from split_cost: that field
	 * tunes the unrelated descent's own split/keep decision, and sharing it
	 * here meant calibrating one for the probe loop silently detuned the
	 * other's SC_PROBE_MIN early-exit guard too.
	 */
	double		probe_split_cost;

	/*
	 * Robustness guard against density underestimates: a partially covered
	 * cell may not be larger than max_area_ratio * area(region), and gaps are
	 * only merged under the same bound.  0 disables (trust the density model).
	 */
	double		max_area_ratio;

	int			use_seed;		/* fast start for small cones (default on) */
	int			direct;			/* closed-form order for cones (default on) */

	/*
	 * Diagnostics, not for production use.  force_order >= 0 covers at that
	 * order whatever the cost model says, which is how test/bench measure the
	 * cost of every order and check where the model's choice lands on that
	 * curve.  -1 (the default) lets the model choose.
	 */
	int			force_order;
} sc_cover_params;

typedef struct sc_range
{
	int64_t		lo,
				hi;
} sc_range;

typedef struct sc_cover
{
	int			n;
	sc_range   *r;
	double		exp_rows;		/* expected rows inside the covering */
	double		area;			/* steradians covered */
	int			steps;			/* cell classifications performed */
	int			deepest;		/* deepest order reached */
	double		rho;			/* density the order was chosen from, rows/sr */
	int			order;			/* order the cost model asked for (-1: n/a) */
} sc_cover;

/*
 * region constructors; return NULL on success or a static error message.
 *
 * need_covering controls whether out_c2[]/in_c2[]/sin_rho[] -- read by
 * sc_region_classify_cap() alone, for the pixel-by-pixel descent a GiST/
 * SP-GiST index walk or a planner covering performs -- are ever filled in.
 * sc_region_contains(), sc_region_contains_region() and sc_region_overlaps()
 * -- the exact test a row-at-a-time predicate like
 * skycell_region_overlap()/_covers()/_covered_by() runs -- never touch
 * them. Pass false from a call site that only ever reaches those three
 * functions; every index/covering call site must still pass true.
 *
 * For a cone, out_c2[]/in_c2[] are filled lazily by sc_region_classify_cap()
 * itself, one order at a time, the first time that order is actually
 * classified (tracked in sc_region.filled) -- not here, and not for every
 * order 0..SC_MAX_ORDER as an earlier version did. A single covering only
 * ever classifies a narrow band of orders (the seed order up to the order
 * the cost model chose, typically a handful out of 30), so filling the rest
 * was wasted work on every call, up to 4 sin()/pow() calls apiece. need_covering
 * stays as the call site's declaration of intent -- true if
 * sc_region_classify_cap() may be called on this region at all -- even
 * though for a cone the fill itself no longer happens here.
 *
 * sin_rho[] (the polygon analogue) is a single sin() per order, a sixth of
 * the cone table's cost, and is still filled eagerly: not worth the same
 * treatment.
 */
const char *sc_region_cone(sc_region *r, double ra_deg, double dec_deg, double radius_deg,
							bool need_covering);

/*
 * The parameters of a cone search, as its exact test reads them: false when
 * the cone holds nothing (a NaN or infinite centre, a NaN or negative
 * radius), else true with an infinite radius made the whole sky.  The search
 * paths call this before sc_region_cone(), which rejects such values as a
 * constructor must (0.55).
 */
static inline bool
sc_cone_search_args(double ra0, double dec0, double *radius)
{
	if (!isfinite(ra0) || !isfinite(dec0) || !(*radius >= 0))
		return false;
	if (*radius > 180.0)
		*radius = 180.0;
	return true;
}
const char *sc_region_poly(sc_region *r, int nv, const double *ra_deg, const double *dec_deg,
							bool need_covering);
void		sc_region_free(sc_region *r);

/*
 * A MOC from n order-29 cell ranges [lo[i], hi[i]], in any order, overlapping
 * or not (copied, sorted and merged).  n may be 0: the empty region.
 */
const char *sc_region_moc(sc_region *r, const int64_t *lo, const int64_t *hi, int n);

/*
 * A composite of n regions (UNION, INTERSECTION: n >= 2; DIFFERENCE: 2; NOT:
 * 1).  The kids are moved into r, which then owns them; they must have been
 * built for a covering (need_covering) if r will be.
 */
const char *sc_region_combine(sc_region *r, sc_region_kind op, const sc_region *kids, int n);

/* exact point-in-region test */
int			sc_region_contains(const sc_region *r, sc_vec3 p);

/* region predicates: a inside b, and a meets b (ADQL CONTAINS / INTERSECTS) */
int			sc_region_contains_region(const sc_region *a, const sc_region *b);
int			sc_region_overlaps(const sc_region *a, const sc_region *b);

/* distance from a point to a region's boundary; 0 inside (radians) */
double		sc_region_distance(const sc_region *r, sc_vec3 p);

/* the centre of mass, a cone's centre (ADQL CENTROID); may lie outside a
 * non-convex polygon */
sc_vec3		sc_region_centroid(const sc_region *r);

/*
 * Area (steradians) and moment (the integral of the unit vector over the
 * region; its direction is the centroid) of any region; *err bounds the
 * area's error.  sc_region_integrate() integrates over HEALPix cells.
 * sc_region_measure(), what AREA and CENTROID use, is exact: from the set
 * operations where they decide it (disjoint pieces, a piece inside another,
 * a NOT), from the boundary where cones and polygons overlap; it integrates
 * only overlapping pieces with a MOC among them, or a region larger than a
 * hemisphere.
 */
void		sc_region_integrate(const sc_region *r, double *area, sc_vec3 *moment, double *err);
void		sc_region_measure(const sc_region *r, double *area, sc_vec3 *moment, double *err);

/*
 * A cheap, valid (not necessarily minimal) enclosing spherical cap: exact for
 * a cone (it already is one), centroid + farthest vertex for a polygon.  For
 * a GiST index key, not the cost-based covering above -- a cap is a single
 * fixed-size bound, cheap to union/compare, not a set of HEALPix ranges.
 */
void		sc_region_bounding_cap(const sc_region *r, sc_vec3 *center, double *radius);

/* use exact cell corners for cones (1, default) or the bounding cap (0) */
extern int	sc_exact_cells;
extern int	sc_order_probe;

/* classify the pixel (order, pix) against the region (conservative) */
sc_class	sc_region_classify(const sc_region *r, int order, int64_t pix, double *f_out);

/*
 * whether a cell sc_region_classify() finds PARTIAL meets the region, to
 * within 1/16 of its size: refined SC_MEET_REFINE orders deeper
 */
#define SC_MEET_REFINE 4
bool		sc_region_cell_meets(const sc_region *r, int order, int64_t pix);

/* the same, always by the bounding cap: cheaper, looser */
sc_class	sc_region_classify_cap(const sc_region *r, int order, int64_t pix, double *f_out);

/* expected number of rows with cell in [lo, hi] */
double		sc_density_rows(const sc_density *d, int64_t lo, int64_t hi);

void		sc_cover_params_default(sc_cover_params *p);
void		sc_cover_compute(const sc_region *r, const sc_density *d,
							 const sc_cover_params *p, sc_cover *out);
void		sc_cover_free(sc_cover *c);

/* rows expected in the region itself, given its covering */
double		sc_region_expected_rows(const sc_region *r, const sc_density *d, const sc_cover *cov);

/* 0 when the cone can hold no order-29 cell in [kmin, kmax] (cover.c) */
int			sc_cone_may_meet_keys(const sc_region *r, int64_t kmin, int64_t kmax);
/* the interval of order-29 cells a cone can hold (cover.c) */
void		sc_cone_key_bounds(const sc_region *r, int64_t *lo, int64_t *hi);

/* steradians per order-29 pixel */
#define SC_PIX29_AREA (4.0 * 3.14159265358979323846 / (double) SC_NPIX29)

#endif
