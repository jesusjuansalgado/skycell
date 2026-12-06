/*
 * cover.c -- cost-based HEALPix coverings of sky regions (see cover.h).
 */
#include "sc_alloc.h"
#include <math.h>
#include <string.h>
#include "cover.h"

/*
 * Numerical margin added to every OUT decision, in radians.
 *
 * Classifying a cell OUT removes it from the covering, so it is the only
 * classification that can lose rows; IN and PARTIAL cannot (the exact
 * predicate re-tests every row the index returns).  The geometry here is a
 * handful of dot products, cross products and an asin per cell, each of which
 * carries a relative error of a few ulp, so the accumulated error on an angle
 * is bounded well below 1e-13 rad for any unit vectors.  2e-13 rad (40 pas)
 * is that bound with room to spare, and is far below the 0.4 mas resolution
 * of an order-29 cell, so it costs nothing in false positives.
 */
#define SC_ANG_EPS 2e-13

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef Max
#define Max(a, b) ((a) > (b) ? (a) : (b))
#endif
#ifndef Min
#define Min(a, b) ((a) < (b) ? (a) : (b))
#endif

#ifdef SC_COVER_TRACE
#include <stdio.h>
int			sc_cover_trace = 0;
#define TRACE(...) do { if (sc_cover_trace) fprintf(stderr, __VA_ARGS__); } while (0)
#else
#define TRACE(...) ((void) 0)
#endif

static inline double
clamp01(double x)
{
	return x < 0 ? 0 : (x > 1 ? 1 : x);
}

static inline sc_vec3
vnormalize(sc_vec3 a)
{
	double		n = sqrt(sc_dot(a, a));

	a.x /= n;
	a.y /= n;
	a.z /= n;
	return a;
}

/* ------------------------------------------------------------------ */
/* regions                                                            */
/* ------------------------------------------------------------------ */

const char *
sc_region_cone(sc_region *r, double ra_deg, double dec_deg, double radius_deg,
			   bool need_covering)
{
	memset(r, 0, sizeof(*r));
	if (!isfinite(ra_deg) || !isfinite(dec_deg) || !isfinite(radius_deg))
		return "cone parameters must be finite";
	if (dec_deg < -90.0 || dec_deg > 90.0)
		return "declination must be within [-90, 90]";

	r->kind = SC_REGION_CONE;
	r->center = sc_radec2vec(ra_deg, dec_deg);
	r->center_pix = sc_ang2pix(SC_MAX_ORDER, ra_deg, dec_deg);
	r->radius = radius_deg * (M_PI / 180.0);
	if (r->radius > M_PI)
		r->radius = M_PI;
	r->area = (r->radius < 0) ? 0.0 : 4.0 * M_PI * pow(sin(r->radius / 2.0), 2);

	/*
	 * out_c2[]/in_c2[] are filled lazily, order by order, by
	 * ensure_cone_bounds() below -- need_covering is kept only as the call
	 * site's declaration of intent (see cover.h); memset() above already
	 * zeroed filled[] and both tables, which is the lazy state.
	 */
	(void) need_covering;
	return NULL;
}

/*
 * Fill out_c2[order]/in_c2[order] for a cone, if not already done.
 *
 * Called from sc_region_classify_cap(), the only reader, immediately before
 * it uses either value -- one order at a time, so a covering that only ever
 * visits a handful of the 30 orders (the common case: a seed order up to
 * whatever order the cost model chose) pays for a handful, not for every
 * order whether visited or not.  sc_region itself is always backend-local
 * and never shared across calls, so mutating it through a cast-away-const
 * pointer here is safe; see cover.h on why the parameter stays const.
 */
static inline __attribute__((always_inline)) void
ensure_cone_bounds(const sc_region *r_in, int order)
{
	sc_region  *r = (sc_region *) r_in;
	double		rho,
				a,
				b;

	if (r->filled & ((uint32_t) 1 << order))
		return;

	rho = sc_pixrad(order);
	a = r->radius + rho;
	b = r->radius - rho;
	if (r->radius < 0)
		r->out_c2[order] = -1.0;	/* empty region: everything OUT */
	else if (a >= M_PI)
		r->out_c2[order] = 5.0;		/* chord^2 <= 4: never OUT */
	else
		r->out_c2[order] = 4.0 * pow(sin(fmin(M_PI, a + SC_ANG_EPS) / 2.0), 2);
	r->in_c2[order] = (b < 0) ? -1.0 : 4.0 * pow(sin(b / 2.0), 2);
	r->filled |= (uint32_t) 1 << order;
}

/*
 * sin(rho + eps) for a polygon's cells at this order.  Filled eagerly when the
 * polygon was built for coverings; a polygon decoded only for membership tests
 * (zeroed table) can still reach sc_region_classify_cap() as part of a
 * region-against-region test with a composite, so it is filled here on first use.
 */
static inline double
poly_sin_rho(const sc_region *r_in, int order)
{
	sc_region  *r = (sc_region *) r_in;

	if (r->sin_rho[order] == 0)
		r->sin_rho[order] = sin(sc_pixrad(order) + SC_ANG_EPS);
	return r->sin_rho[order];
}

static const char *
poly_setup(sc_region *r)
{
	for (int i = 0; i < r->nv; i++)
	{
		/*
		 * a x (b - a), not a x b: the same vector, but for a short edge the
		 * difference is exact and a x b is not -- its rounding, ~1e-16 in
		 * each component, is relative to the edge length once normalised,
		 * and tilts the edge plane by ~1e-16 / length rad.
		 */
		sc_vec3		a = r->v[i],
					b = r->v[(i + 1) % r->nv];
		sc_vec3		c = sc_cross(a, (sc_vec3) {b.x - a.x, b.y - a.y, b.z - a.z});

		if (sqrt(sc_dot(c, c)) < 1e-15)
			return "polygon has a zero-length edge (repeated vertex?)";
		r->n[i] = vnormalize(c);
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* non-convex polygons                                                */
/* ------------------------------------------------------------------ */

/*
 * A polygon whose vertices all lie in the open hemisphere around a point g
 * maps, under the gnomonic projection tangent at g, to a plane polygon whose
 * edges are straight: the projection sends great circles to lines.  So a
 * non-convex polygon is cut into convex pieces in that plane -- ear clipping
 * into triangles, then Hertel-Mehlhorn merging, which drops every diagonal
 * whose removal leaves both sides convex (at most 4x the minimum number of
 * pieces) -- and each piece is an ordinary convex polygon on the sphere,
 * with the polygon's own vertices.  Containment is "in some piece"; the
 * boundary ring is kept whole for everything else (distances, edge
 * crossings, cell classification), so the diagonals never show.
 */
typedef struct
{
	double		x,
				y;
} pt2;

static inline pt2
gnomonic(const sc_vec3 *f, sc_vec3 v)
{
	double		w = sc_dot(v, f[0]);

	return (pt2) {sc_dot(v, f[1]) / w, sc_dot(v, f[2]) / w};
}

static inline sc_vec3
gnomonic_inv(const sc_vec3 *f, pt2 p)
{
	return vnormalize((sc_vec3) {f[0].x + p.x * f[1].x + p.y * f[2].x,
								 f[0].y + p.x * f[1].y + p.y * f[2].y,
								 f[0].z + p.x * f[1].z + p.y * f[2].z});
}

/* the tangent plane at unit g: f = {g, e1, e2}, with (e1, e2, g) right-handed */
static void
plane_frame(sc_vec3 g, sc_vec3 *f)
{
	f[0] = g;
	f[1] = vnormalize(sc_cross(g, fabs(g.z) < 0.9 ? (sc_vec3) {0, 0, 1} : (sc_vec3) {1, 0, 0}));
	f[2] = sc_cross(g, f[1]);
}

/* twice the signed area of (a, b, c): > 0 counter-clockwise */
static inline double
orient2(pt2 a, pt2 b, pt2 c)
{
	return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

/*
 * Positions in the plane are good to about this, in tangent-plane units
 * (radians near g): a vertex given in degrees rounds to ~5e-16 rad, and
 * the projection adds a few ulp.  Turns and gaps below it are noise.
 */
#define SC_PLANE_EPS 1e-14

/* is the turn a -> b -> c straight (to rounding), forward or back? */
static inline int
straight2(pt2 a, pt2 b, pt2 c)
{
	/* b within SC_PLANE_EPS of the line through a and c, or of a or c */
	double		lac = Max(hypot(c.x - a.x, c.y - a.y),
						  Max(hypot(b.x - a.x, b.y - a.y), hypot(c.x - b.x, c.y - b.y)));

	return fabs(orient2(a, b, c)) <= SC_PLANE_EPS * lac;
}

/* do the closed segments a-b and c-d meet? */
static int
segments_meet(pt2 a, pt2 b, pt2 c, pt2 d)
{
	double		o1 = orient2(a, b, c),
				o2 = orient2(a, b, d),
				o3 = orient2(c, d, a),
				o4 = orient2(c, d, b),
				lab = hypot(b.x - a.x, b.y - a.y);

	/*
	 * Collinear to rounding -- two edges along one great circle, like the
	 * tops of a U's arms -- and the signs below are noise: do their extents
	 * along a-b overlap?
	 */
	if (fabs(o1) <= SC_PLANE_EPS * lab && fabs(o2) <= SC_PLANE_EPS * lab)
	{
		double		ux = b.x - a.x,
					uy = b.y - a.y,
					tc = (c.x - a.x) * ux + (c.y - a.y) * uy,
					td = (d.x - a.x) * ux + (d.y - a.y) * uy,
					tb = ux * ux + uy * uy;

		return Max(tc, td) >= 0 && Min(tc, td) <= tb;
	}
	return ((o1 <= 0 && o2 >= 0) || (o1 >= 0 && o2 <= 0)) &&
		((o3 <= 0 && o4 >= 0) || (o3 >= 0 && o4 <= 0));
}

/* spherical area of the triangle (a, b, c), Van Oosterom & Strackee */
static double
tri_area(sc_vec3 a, sc_vec3 b, sc_vec3 c)
{
	/*
	 * a . (b x c) from the differences b - a and c - a: the same value, but
	 * the plain triple product of three nearby unit vectors cancels down to
	 * the area from terms the size of the edges, ~1e-16 / area relative
	 */
	sc_vec3		ab = {b.x - a.x, b.y - a.y, b.z - a.z},
				ac = {c.x - a.x, c.y - a.y, c.z - a.z};
	double		num = fabs(sc_dot(a, sc_cross(ab, ac)));
	double		den = 1.0 + sc_dot(a, b) + sc_dot(b, c) + sc_dot(c, a);

	return 2.0 * atan2(num, den);
}

static const char *poly_setup(sc_region *r);

/* reverse the ring in place (v[] and its projection), and redo the normals */
static const char *
poly_reverse(sc_region *r, pt2 *pt)
{
	for (int i = 0; i < r->nv / 2; i++)
	{
		sc_vec3		t = r->v[i];
		pt2			q = pt[i];

		r->v[i] = r->v[r->nv - 1 - i];
		r->v[r->nv - 1 - i] = t;
		pt[i] = pt[r->nv - 1 - i];
		pt[r->nv - 1 - i] = q;
	}
	return poly_setup(r);
}

/* one diagonal of the triangulation: triangle ta has edge a->b, tb has b->a */
typedef struct
{
	int			a,
				b,
				ta,
				tb;
} diag_t;

static int
uf_find(int *parent, int i)
{
	while (parent[i] != i)
		i = parent[i] = parent[parent[i]];
	return i;
}

/* position of vertex index x in the part list p[0..n) */
static int
part_pos(const int *p, int n, int x)
{
	for (int i = 0; i < n; i++)
		if (p[i] == x)
			return i;
	return -1;
}

/*
 * Set up r (ring in r->v[]/r->n[], vertex mean g) as a non-convex polygon.
 * Returns NULL or an error message.
 */
static const char *
poly_nonconvex(sc_region *r, sc_vec3 g)
{
	int			nv = r->nv;
	sc_vec3	   *f = r->frame;
	pt2		   *pt;
	int		   *prev,
			   *next,
			   *owner,
			   *tri,
			   *parent,
			  **part,
			   *plen;
	diag_t	   *diag;
	int			ntri = 0,
				ndiag = 0,
				left = nv,
				i,
				stall = 0;
	double		area2 = 0;
	const char *err = NULL;

	plane_frame(g, f);

	pt = SC_MALLOC(sizeof(pt2) * nv);
	prev = SC_MALLOC(sizeof(int) * nv);
	next = SC_MALLOC(sizeof(int) * nv);
	owner = SC_MALLOC(sizeof(int) * nv);
	tri = SC_MALLOC(sizeof(int) * 3 * nv);
	parent = SC_MALLOC(sizeof(int) * nv);
	plen = SC_MALLOC(sizeof(int) * nv);
	part = SC_MALLOC(sizeof(int *) * nv);
	diag = SC_MALLOC(sizeof(diag_t) * 3 * nv);
	memset(part, 0, sizeof(int *) * nv);

	/* every vertex strictly inside g's hemisphere, else the plane cannot hold it */
	for (i = 0; i < nv; i++)
	{
		if (sc_dot(r->v[i], g) <= 1e-9)
		{
			err = "polygon must be smaller than a hemisphere";
			goto done;
		}
		pt[i] = gnomonic(f, r->v[i]);
	}

	/* counter-clockwise in the plane is interior-on-the-left on the sphere */
	for (i = 0; i < nv; i++)
		area2 += pt[i].x * pt[(i + 1) % nv].y - pt[(i + 1) % nv].x * pt[i].y;
	if (area2 == 0)
	{
		err = "polygon has zero area";
		goto done;
	}
	if (area2 < 0 && (err = poly_reverse(r, pt)) != NULL)
		goto done;

	/*
	 * Simple: no two edges meet except adjacent ones at their shared vertex,
	 * and no edge doubles back along the one before it.
	 */
	for (i = 0; i < nv; i++)
	{
		pt2			a = pt[i],
					b = pt[(i + 1) % nv],
					c = pt[(i + 2) % nv];

		if (straight2(a, b, c) &&
			(b.x - a.x) * (c.x - b.x) + (b.y - a.y) * (c.y - b.y) < 0)
		{
			err = "polygon edges must not cross (the polygon must be simple)";
			goto done;
		}
		for (int j = i + 2; j < nv; j++)
		{
			if (i == 0 && j == nv - 1)
				continue;		/* adjacent across the wrap */
			if (segments_meet(a, b, pt[j], pt[(j + 1) % nv]))
			{
				err = "polygon edges must not cross (the polygon must be simple)";
				goto done;
			}
		}
	}

	/*
	 * Ear clipping.  owner[i] is the triangle on the far side of the
	 * remaining ring's edge i -> next[i], or -1 for an edge of the polygon
	 * itself; each ear clipped across an owned edge records that diagonal.
	 */
	for (i = 0; i < nv; i++)
	{
		prev[i] = (i + nv - 1) % nv;
		next[i] = (i + 1) % nv;
		owner[i] = -1;
	}
	i = 0;
	while (left >= 3)
	{
		int			p = prev[i],
					q = next[i],
					ear;

		if (straight2(pt[p], pt[i], pt[q]))
		{
			/* a vertex on a straight run: drop it, no triangle */
			next[p] = q;
			prev[q] = p;
			owner[p] = -1;
			left--;
			stall = 0;
			i = p;
			continue;
		}
		ear = orient2(pt[p], pt[i], pt[q]) > 0;
		for (int k = next[q]; ear && k != p; k = next[k])
			if (orient2(pt[p], pt[i], pt[k]) >= 0 && orient2(pt[i], pt[q], pt[k]) >= 0 &&
				orient2(pt[q], pt[p], pt[k]) >= 0)
				ear = 0;		/* another vertex inside or on the triangle */
		if (!ear)
		{
			i = q;
			if (++stall > left)
			{
				/*
				 * No ear left.  For a simple polygon that only happens when
				 * what remains is a sliver thinner than SC_PLANE_EPS -- the
				 * rounding of the cuts so far -- and then the triangles are
				 * already the polygon.
				 */
				double		a2 = 0,
							per = 0;
				int			k = i;

				do
				{
					a2 += pt[k].x * pt[next[k]].y - pt[next[k]].x * pt[k].y;
					per += hypot(pt[next[k]].x - pt[k].x, pt[next[k]].y - pt[k].y);
					k = next[k];
				} while (k != i);
				if (fabs(a2) <= SC_PLANE_EPS * per)
					break;
				err = "polygon is degenerate (no triangulation)";
				goto done;
			}
			continue;
		}

		tri[3 * ntri] = p;
		tri[3 * ntri + 1] = i;
		tri[3 * ntri + 2] = q;
		if (owner[p] >= 0)
			diag[ndiag++] = (diag_t) {p, i, ntri, owner[p]};
		if (owner[i] >= 0)
			diag[ndiag++] = (diag_t) {i, q, ntri, owner[i]};
		if (left == 3)
		{
			if (owner[q] >= 0)
				diag[ndiag++] = (diag_t) {q, p, ntri, owner[q]};
			ntri++;
			break;
		}
		next[p] = q;
		prev[q] = p;
		owner[p] = ntri;		/* the ring's new edge p -> q is the triangle's q -> p */
		ntri++;
		left--;
		stall = 0;
		i = q;
	}
	if (ntri == 0)
	{
		err = "polygon has zero area";
		goto done;
	}

	for (int t = 0; t < ntri; t++)
		r->area += tri_area(r->v[tri[3 * t]], r->v[tri[3 * t + 1]], r->v[tri[3 * t + 2]]);

	/* Hertel-Mehlhorn: drop each diagonal that leaves both corners convex */
	for (int t = 0; t < ntri; t++)
	{
		parent[t] = t;
		plen[t] = 3;
		part[t] = SC_MALLOC(sizeof(int) * 3);
		memcpy(part[t], &tri[3 * t], sizeof(int) * 3);
	}
	for (int d = 0; d < ndiag; d++)
	{
		int			A = uf_find(parent, diag[d].ta),
					B = uf_find(parent, diag[d].tb),
					na = plen[A],
					nb = plen[B],
					pa = part_pos(part[A], na, diag[d].a),	/* A: ... a, b ... */
					pb = part_pos(part[B], nb, diag[d].b),	/* B: ... b, a ... */
				   *m;
		int			a_prev = part[A][(pa + na - 1) % na],
					b_next = part[A][(pa + 2) % na],
					a_next = part[B][(pb + 2) % nb],
					b_prev = part[B][(pb + nb - 1) % nb];
		int			k = 0;

		if (orient2(pt[a_prev], pt[diag[d].a], pt[a_next]) < 0 ||
			orient2(pt[b_prev], pt[diag[d].b], pt[b_next]) < 0)
			continue;			/* the merged piece would be reflex at a or b */

		/* A from b round to a, then B after a round to before b */
		m = SC_MALLOC(sizeof(int) * (na + nb - 2));
		for (int j = 0; j < na; j++)
			m[k++] = part[A][(pa + 1 + j) % na];
		for (int j = 0; j < nb - 2; j++)
			m[k++] = part[B][(pb + 2 + j) % nb];
		SC_FREE(part[A]);
		SC_FREE(part[B]);
		part[B] = NULL;
		part[A] = m;
		plen[A] = k;
		parent[B] = A;
	}

	/* the pieces, as convex polygons on the sphere */
	r->parts = SC_MALLOC(sizeof(sc_region) * ntri);
	for (int t = 0; t < ntri; t++)
	{
		sc_region  *q;

		if (parent[t] != t)
			continue;
		q = &r->parts[r->nparts++];
		memset(q, 0, sizeof(*q));
		q->kind = SC_REGION_POLY;
		q->nv = plen[t];
		q->v = SC_MALLOC(sizeof(sc_vec3) * q->nv);
		q->n = SC_MALLOC(sizeof(sc_vec3) * q->nv);
		for (int j = 0; j < q->nv; j++)
			q->v[j] = r->v[part[t][j]];
		if ((err = poly_setup(q)) != NULL)
			goto done;
	}

done:
	for (int t = 0; t < ntri; t++)
		if (part[t])
			SC_FREE(part[t]);
	SC_FREE(pt);
	SC_FREE(prev);
	SC_FREE(next);
	SC_FREE(owner);
	SC_FREE(tri);
	SC_FREE(parent);
	SC_FREE(plen);
	SC_FREE(part);
	SC_FREE(diag);
	return err;
}

/* the least of v[i].g: > 0 when every vertex is in g's open hemisphere */
static double
min_dot(const sc_vec3 *v, int nv, sc_vec3 g)
{
	double		m = 2.0;

	for (int i = 0; i < nv; i++)
		m = fmin(m, sc_dot(v[i], g));
	return m;
}

/*
 * A centre whose open hemisphere holds every vertex, when the vertex mean's
 * does not -- vertices bunched on one side pull the mean towards them.  The
 * direction of the centre of the smallest ball round the vertices, which is
 * the centre of the smallest cap round them on the sphere, by the
 * Badoiu-Clarkson iteration: step towards the farthest vertex by 1/(k+1).
 * Close enough after a few thousand steps for what it is for, a hemisphere
 * with room to spare; a polygon that needs it closer than that is nearly a
 * hemisphere itself.
 */
static sc_vec3
enclosing_centre(const sc_vec3 *v, int nv)
{
	sc_vec3		c = v[0];

	for (int k = 1; k <= 4000; k++)
	{
		int			far = 0;
		double		fd = -1;

		for (int i = 0; i < nv; i++)
		{
			double		dx = v[i].x - c.x,
						dy = v[i].y - c.y,
						dz = v[i].z - c.z,
						d = dx * dx + dy * dy + dz * dz;

			if (d > fd)
			{
				fd = d;
				far = i;
			}
		}
		c.x += (v[far].x - c.x) / (k + 1);
		c.y += (v[far].y - c.y) / (k + 1);
		c.z += (v[far].z - c.z) / (k + 1);
	}
	return sqrt(sc_dot(c, c)) < 1e-12 ? c : vnormalize(c);
}

const char *
sc_region_poly(sc_region *r, int nv, const double *ra_deg, const double *dec_deg,
			   bool need_covering)
{
	sc_vec3		g = {0, 0, 0};
	double		orient = 0;
	const char *err;
	int			convex = 1;

	memset(r, 0, sizeof(*r));
	if (nv < 3)
		return "polygon needs at least 3 vertices";

	r->kind = SC_REGION_POLY;
	r->nv = nv;
	r->v = SC_MALLOC(sizeof(sc_vec3) * nv);
	r->n = SC_MALLOC(sizeof(sc_vec3) * nv);
	for (int i = 0; i < nv; i++)
	{
		if (!isfinite(ra_deg[i]) || !isfinite(dec_deg[i]) ||
			dec_deg[i] < -90.0 || dec_deg[i] > 90.0)
			return "polygon vertex out of range";
		r->v[i] = sc_radec2vec(ra_deg[i], dec_deg[i]);
		g.x += r->v[i].x;
		g.y += r->v[i].y;
		g.z += r->v[i].z;
	}
	/*
	 * The centre the polygon is handled round: the vertex mean, or when some
	 * vertex is not in its open hemisphere, the centre of the smallest cap
	 * round the vertices.  A polygon that fits in no hemisphere is refused.
	 */
	if (sqrt(sc_dot(g, g)) >= 1e-9)
		g = vnormalize(g);
	if (sqrt(sc_dot(g, g)) < 1e-9 || min_dot(r->v, nv, g) <= 1e-9)
	{
		g = enclosing_centre(r->v, nv);
		if (sqrt(sc_dot(g, g)) < 1e-9 || min_dot(r->v, nv, g) <= 1e-9)
			return "polygon must be smaller than a hemisphere";
	}

	if ((err = poly_setup(r)) != NULL)
		return err;
	for (int i = 0; i < nv; i++)
		orient += sc_dot(r->n[i], g);
	if (orient < 0)
	{
		/* clockwise: reverse so the interior is on the left of each edge */
		for (int i = 0; i < nv / 2; i++)
		{
			sc_vec3		t = r->v[i];

			r->v[i] = r->v[nv - 1 - i];
			r->v[nv - 1 - i] = t;
		}
		if ((err = poly_setup(r)) != NULL)
			return err;
	}

	/* convex: every vertex on the inner side of every edge */
	for (int i = 0; i < nv && convex; i++)
	{
		if (sc_dot(r->n[i], g) <= 0)
			convex = 0;
		for (int j = 0; j < nv && convex; j++)
		{
			if (j == i || j == (i + 1) % nv)
				continue;
			if (sc_dot(r->n[i], r->v[j]) < -1e-12)
				convex = 0;
		}
	}

	if (!convex)
	{
		if ((err = poly_nonconvex(r, g)) != NULL)
			return err;
	}
	else
	{
		/* area: fan of triangles (g, v_i, v_i+1) */
		for (int i = 0; i < nv; i++)
			r->area += tri_area(g, r->v[i], r->v[(i + 1) % nv]);
	}

	if (!need_covering)
		return NULL;				/* sin_rho[]: only sc_region_classify_cap() reads this */

	for (int k = 0; k <= SC_MAX_ORDER; k++)
		r->sin_rho[k] = sin(sc_pixrad(k) + SC_ANG_EPS);
	return NULL;
}

void
sc_region_free(sc_region *r)
{
	if (r->v)
		SC_FREE(r->v);
	if (r->n)
		SC_FREE(r->n);
	r->v = r->n = NULL;
	if (r->parts)
	{
		for (int i = 0; i < r->nparts; i++)
			sc_region_free(&r->parts[i]);
		SC_FREE(r->parts);
	}
	r->parts = NULL;
	r->nparts = 0;
	if (r->kids)
	{
		for (int i = 0; i < r->nkids; i++)
			sc_region_free(&r->kids[i]);
		SC_FREE(r->kids);
	}
	r->kids = NULL;
	r->nkids = 0;
	if (r->mlo)
		SC_FREE(r->mlo);
	if (r->mhi)
		SC_FREE(r->mhi);
	r->mlo = r->mhi = NULL;
	r->nmoc = 0;
}

/* ------------------------------------------------------------------ */
/* MOCs: sets of HEALPix cells                                         */
/* ------------------------------------------------------------------ */

/*
 * A MOC (IVOA Multi-Order Coverage map) is kept as the order-29 cell ranges
 * it covers, sorted and merged: the form the index key has, so a cell is
 * classified, and a point tested, exactly, by a binary search.  A point is in
 * the MOC when the order-29 cell holding it is, which is what the index
 * answers for a row; at the 0.4 mas scale of those cells, that is the
 * region's boundary.
 */

typedef struct
{
	int64_t		lo,
				hi;
} moc_pair;

static int
moc_pair_cmp(const void *a, const void *b)
{
	int64_t		x = ((const moc_pair *) a)->lo,
				y = ((const moc_pair *) b)->lo;

	return (x > y) - (x < y);
}

/*
 * Calls f(order, pix, arg) for each of the largest aligned cells the range
 * [lo, hi] splits into: at most six a level, ascending.
 */
static void
moc_range_cells(int64_t lo, int64_t hi, void (*f) (int, int64_t, void *), void *arg)
{
	int64_t		end = hi + 1;

	while (lo < end)
	{
		int			j = 2 * SC_MAX_ORDER;

		while (j > 0 && ((lo & (((int64_t) 1 << j) - 1)) != 0 || lo + ((int64_t) 1 << j) > end))
			j -= 2;
		f(SC_MAX_ORDER - j / 2, lo >> j, arg);
		lo += (int64_t) 1 << j;
	}
}

typedef struct
{
	sc_vec3		sum;
	sc_vec3		c;
	double		radius;
	int			order;
} moc_cap_acc;

static void
moc_cap_moment(int order, int64_t pix, void *arg)
{
	moc_cap_acc *a = arg;
	sc_vec3		v = sc_pix2vec(order, pix);
	double		w = ldexp(1.0, -2 * order);	/* cell area, in order-0 cells */

	a->sum.x += w * v.x;
	a->sum.y += w * v.y;
	a->sum.z += w * v.z;
	if (order > a->order)
		a->order = order;
}

static void
moc_cap_reach(int order, int64_t pix, void *arg)
{
	moc_cap_acc *a = arg;

	a->radius = fmax(a->radius, sc_angle(a->c, sc_pix2vec(order, pix)) + sc_pixrad(order));
}

const char *
sc_region_moc(sc_region *r, const int64_t *lo, const int64_t *hi, int n)
{
	moc_pair   *p;
	int			m = 0;
	double		cells = 0,
				norm;
	moc_cap_acc acc = {{0, 0, 0}, {0, 0, 1}, 0, 0};

	memset(r, 0, sizeof(*r));
	r->kind = SC_REGION_MOC;
	p = SC_MALLOC(sizeof(moc_pair) * (n > 0 ? n : 1));
	for (int i = 0; i < n; i++)
	{
		if (lo[i] < 0 || hi[i] < lo[i] || hi[i] >= SC_NPIX29)
		{
			SC_FREE(p);
			return "a MOC cell range is out of order or off the sky";
		}
		p[i].lo = lo[i];
		p[i].hi = hi[i];
	}
	if (n > 1)
		qsort(p, n, sizeof(moc_pair), moc_pair_cmp);
	for (int i = 1; i < n; i++)
	{
		if (p[i].lo <= p[m].hi + 1)
			p[m].hi = p[i].hi > p[m].hi ? p[i].hi : p[m].hi;
		else
			p[++m] = p[i];
	}
	r->nmoc = n > 0 ? m + 1 : 0;
	r->mlo = SC_MALLOC(sizeof(int64_t) * (r->nmoc > 0 ? r->nmoc : 1));
	r->mhi = SC_MALLOC(sizeof(int64_t) * (r->nmoc > 0 ? r->nmoc : 1));
	for (int i = 0; i < r->nmoc; i++)
	{
		r->mlo[i] = p[i].lo;
		r->mhi[i] = p[i].hi;
		cells += (double) (p[i].hi - p[i].lo) + 1.0;
	}
	SC_FREE(p);
	r->area = cells * SC_PIX29_AREA;

	/* an enclosing cap, round the cells' centre of area */
	for (int i = 0; i < r->nmoc; i++)
		moc_range_cells(r->mlo[i], r->mhi[i], moc_cap_moment, &acc);
	r->moc_order = acc.order;
	norm = sqrt(sc_dot(acc.sum, acc.sum));
	if (r->nmoc == 0)
	{
		r->center = acc.c;
		r->radius = -1.0;
	}
	else if (norm < 1e-6 * cells / (double) ((int64_t) 1 << (2 * SC_MAX_ORDER)))
	{
		r->center = acc.c;
		r->radius = M_PI;
		r->moc_balanced = true;
	}
	else
	{
		acc.c = (sc_vec3) {acc.sum.x / norm, acc.sum.y / norm, acc.sum.z / norm};
		acc.radius = 0;
		for (int i = 0; i < r->nmoc; i++)
			moc_range_cells(r->mlo[i], r->mhi[i], moc_cap_reach, &acc);
		r->center = acc.c;
		r->radius = fmin(M_PI, acc.radius + SC_ANG_EPS);
	}
	return NULL;
}

/* the first range ending at or after x (nmoc when none does) */
static int
moc_find(const sc_region *r, int64_t x)
{
	int			a = 0,
				b = r->nmoc;

	while (a < b)
	{
		int			mid = a + (b - a) / 2;

		if (r->mhi[mid] < x)
			a = mid + 1;
		else
			b = mid;
	}
	return a;
}

static int
moc_contains(const sc_region *r, sc_vec3 p)
{
	int64_t		pix = sc_vec2pix(SC_MAX_ORDER, p);
	int			i = moc_find(r, pix);

	return i < r->nmoc && r->mlo[i] <= pix;
}

/* exact: the cell's order-29 range against the MOC's */
static sc_class
classify_moc(const sc_region *r, int order, int64_t pix, double *f_out)
{
	int64_t		lo = sc_pix_lo(order, pix),
				hi = sc_pix_hi(order, pix);
	int			i = moc_find(r, lo);
	double		in = 0;

	if (i == r->nmoc || r->mlo[i] > hi)
	{
		*f_out = 1.0;
		return SC_OUT;
	}
	if (r->mlo[i] <= lo && r->mhi[i] >= hi)
	{
		*f_out = 0.0;
		return SC_IN;
	}
	for (int k = 0; i + k < r->nmoc && r->mlo[i + k] <= hi; k++)
	{
		if (k == 32)
		{
			*f_out = 0.5;
			return SC_PARTIAL;
		}
		in += (double) (Min(hi, r->mhi[i + k]) - Max(lo, r->mlo[i + k])) + 1.0;
	}
	*f_out = 1.0 - in / ((double) (hi - lo) + 1.0);
	return SC_PARTIAL;
}

/* do two MOCs share a cell? */
static int
moc_meets_moc(const sc_region *a, const sc_region *b)
{
	int			i = 0,
				j = 0;

	while (i < a->nmoc && j < b->nmoc)
	{
		if (a->mhi[i] < b->mlo[j])
			i++;
		else if (b->mhi[j] < a->mlo[i])
			j++;
		else
			return 1;
	}
	return 0;
}

/* is every cell of a in b? (ranges are merged, so each of a's lies in one of b's) */
static int
moc_within_moc(const sc_region *a, const sc_region *b)
{
	for (int i = 0; i < a->nmoc; i++)
	{
		int			j = moc_find(b, a->mlo[i]);

		if (j == b->nmoc || b->mlo[j] > a->mlo[i] || b->mhi[j] < a->mhi[i])
			return 0;
	}
	return 1;
}

/*
 * Composite regions: the union, intersection or difference of regions, or the
 * sky less one (STC-S Union, Intersection, Difference, Not), nested freely.
 * A point is in one as the boolean combination of its kids says.  A cell is
 * classified from its kids' classes (classify_composite()), and the covering
 * descends through those exactly as through a polygon's.  The area is only an
 * estimate for the cost model: exact for NOT, an upper bound for the rest.
 */
#define SC_REGION_MAX_DEPTH 32

static int
region_depth(const sc_region *r)
{
	int			d = 0;

	for (int i = 0; i < r->nkids; i++)
		d = (int) fmax(d, region_depth(&r->kids[i]));
	return SC_REGION_IS_COMPOSITE(r) ? d + 1 : 0;
}

const char *
sc_region_combine(sc_region *r, sc_region_kind op, const sc_region *kids, int n)
{
	double		a = 0;

	memset(r, 0, sizeof(*r));
	switch (op)
	{
		case SC_REGION_UNION:
		case SC_REGION_INTERSECTION:
			if (n < 2)
				return "UNION and INTERSECTION need two regions or more";
			break;
		case SC_REGION_DIFFERENCE:
			if (n != 2)
				return "DIFFERENCE takes two regions";
			break;
		case SC_REGION_NOT:
			if (n != 1)
				return "NOT takes one region";
			break;
		default:
			return "not a composite region";
	}
	r->kind = op;
	r->nkids = n;
	r->kids = SC_MALLOC(sizeof(sc_region) * n);
	memcpy(r->kids, kids, sizeof(sc_region) * n);
	if (region_depth(r) > SC_REGION_MAX_DEPTH)
		return "regions nested too deep";

	switch (op)
	{
		case SC_REGION_UNION:
			for (int i = 0; i < n; i++)
				a += kids[i].area;
			a = fmin(a, 4.0 * M_PI);
			break;
		case SC_REGION_INTERSECTION:
			a = kids[0].area;
			for (int i = 1; i < n; i++)
				a = fmin(a, kids[i].area);
			break;
		case SC_REGION_DIFFERENCE:
			a = kids[0].area;
			break;
		default:
			a = fmax(0.0, 4.0 * M_PI - kids[0].area);
			break;
	}
	r->area = a;
	return NULL;
}

static int
composite_contains(const sc_region *r, sc_vec3 p)
{
	switch (r->kind)
	{
		case SC_REGION_UNION:
			for (int i = 0; i < r->nkids; i++)
				if (sc_region_contains(&r->kids[i], p))
					return 1;
			return 0;
		case SC_REGION_INTERSECTION:
			for (int i = 0; i < r->nkids; i++)
				if (!sc_region_contains(&r->kids[i], p))
					return 0;
			return 1;
		case SC_REGION_DIFFERENCE:
			return sc_region_contains(&r->kids[0], p) && !sc_region_contains(&r->kids[1], p);
		default:
			return !sc_region_contains(&r->kids[0], p);
	}
}

int
sc_region_contains(const sc_region *r, sc_vec3 p)
{
	if (SC_REGION_IS_COMPOSITE(r))
		return composite_contains(r, p);
	if (SC_REGION_IS_MOC(r))
		return moc_contains(r, p);
	if (r->kind == SC_REGION_CONE)
		return r->radius >= 0 &&
			(r->radius >= M_PI || sc_chord2(p, r->center) <= 4.0 * pow(sin(r->radius / 2.0), 2));

	/*
	 * -1e-12, not 0: p and r->n[] are typically computed independently (e.g.
	 * the two sides of a region-region overlap test on identical or
	 * boundary-touching polygons), so a point exactly on the boundary can
	 * come out a hair negative by construction rounding alone.  The cone
	 * branch above is already boundary-inclusive (<=); without this slack
	 * the polygon branch is not, and a polygon fails to contain its own
	 * vertices -- see poly_setup's identical tolerance on the same kind of
	 * dot product, a few lines up in this file.
	 */
	if (r->nparts > 0)
	{
		/* non-convex: in some convex piece (shared diagonals overlap in the slack) */
		for (int k = 0; k < r->nparts; k++)
			if (sc_region_contains(&r->parts[k], p))
				return 1;
		return 0;
	}
	for (int i = 0; i < r->nv; i++)
		if (sc_dot(r->n[i], p) < -1e-12)
			return 0;
	return 1;
}

/* how certain a composite's kids' classes must be (classify_composite()) */
typedef enum
{
	CLASSIFY_OUT_SOUND,			/* OUT must be certain: sc_region_classify() */
	CLASSIFY_IN_SOUND,			/* IN must be certain: under a negation */
	CLASSIFY_BOTH_SOUND			/* both: sc_region_classify_cap() */
} classify_mode;

static sc_class classify_composite(const sc_region *r, int order, int64_t pix,
								   double *f_out, classify_mode m);

/* angular distance from p to the minor great-circle arc a-b (unit normal n) */
static double arc_dist(sc_vec3 p, sc_vec3 a, sc_vec3 b, sc_vec3 n);

/* exact cell geometry for cone classification (see classify_cone_exact) */
int			sc_exact_cells = 1;



static double
arc_dist(sc_vec3 p, sc_vec3 a, sc_vec3 b, sc_vec3 n)
{
	double		s = sc_dot(n, p);
	sc_vec3		q = {p.x - s * n.x, p.y - s * n.y, p.z - s * n.z};

	if (sc_dot(sc_cross(a, q), n) >= 0 && sc_dot(sc_cross(q, b), n) >= 0)
		return asin(fmin(1.0, fabs(s)));
	return fmin(sc_angle(p, a), sc_angle(p, b));
}

/*
 * Classify a cell against a cone using the cell's own geometry.
 *
 * Only OUT can lose rows -- IN and PARTIAL both keep the cell, and the exact
 * predicate re-tests every row the index returns -- so OUT is the only
 * decision that needs a bound rather than an estimate.  It uses
 *
 *     R_cell = min(sc_pixrad(order), max_i angle(centre, corner_i)),
 *
 * an upper bound on the distance from the cell's centre to any of its points:
 * sc_pixrad is healpix_base's analytic worst case over the sphere, and the
 * corner term is the cell's own extent, which test/healpix_selftest.c checks
 * over 1.6M boundary points at every order (the extremum of distance from the
 * centre over a cell is attained at a corner).  A cell is OUT when its whole
 * cap lies beyond the cone.
 *
 * IN may use the corners and edge midpoints directly, tightly: calling a cell
 * IN that is only partly inside costs false positives, never rows.
 *
 * An earlier version also decided OUT from the distance to the corner chords,
 * inflating them by 4x the edge's departure from its chord at the midpoint.
 * That is not a bound: where an edge crosses its chord plane near the midpoint
 * the estimate collapses, and healpix_selftest measures the true departure at
 * up to 159x the midpoint value (order 18, deterministic -- fixed seed).  The
 * absolute error was ~1e-8 rad, below the 0.4 mas leaf cell, but small is not
 * zero, so the test is gone.  healpix_selftest prints this ratio itself each
 * run; if it changes, this comment (and the paper's Sect. 2.4) are stale.
 */
static sc_class
classify_cone_exact(const sc_region *r, int order, int64_t pix, double *f_out)
{
	sc_vec3		c[4],
				mid[4],
				centre;
	double		dmax = 0,
				bulge = 0,
				rcell = 0,
				dcentre;

	if (r->radius < 0)
	{
		*f_out = 1.0;
		return SC_OUT;
	}

	sc_pix_corners(order, pix, c);
	centre = sc_pix2vec(order, pix);
	for (int e = 0; e < 4; e++)
	{
		mid[e] = sc_pix_edge_point(order, pix, e, 0.5);
		rcell = fmax(rcell, sc_angle(centre, c[e]));
		/* how far this edge's midpoint leaves the corner chord: IN only */
		bulge = fmax(bulge, sc_angle(centre, mid[e]) - rcell);
	}
	rcell = fmin(rcell, sc_pixrad(order));
	bulge = fmax(bulge, 0.0);

	for (int i = 0; i < 4; i++)
		dmax = fmax(dmax, fmax(sc_angle(r->center, c[i]), sc_angle(r->center, mid[i])));

	/* IN: tight, and safe even if it is optimistic (the cell is kept whole) */
	if (dmax + bulge <= r->radius)
	{
		*f_out = 0.0;
		return SC_IN;
	}

	/* OUT: the cell's proven cap must clear the cone entirely */
	dcentre = sc_angle(r->center, centre);
	if (dcentre - rcell > r->radius + SC_ANG_EPS)
	{
		*f_out = 1.0;
		return SC_OUT;
	}
	*f_out = clamp01(0.5 + (dcentre - rcell - r->radius) / (2.0 * fmax(dmax, 1e-300)));
	return SC_PARTIAL;
}

/* the cap test of a cone, for a cell whose centre c is already known */
static inline sc_class
classify_cap_cone_at(const sc_region *r, int order, sc_vec3 c, double *f_out)
{
	double		c2 = sc_chord2(c, r->center);
	double		d;

	ensure_cone_bounds(r, order);
	if (c2 > r->out_c2[order])
	{
		*f_out = 1.0;
		return SC_OUT;
	}
	if (c2 <= r->in_c2[order])
	{
		*f_out = 0.0;
		return SC_IN;
	}
	d = 2.0 * asin(fmin(1.0, sqrt(c2) / 2.0));
	*f_out = clamp01(0.5 + (d - r->radius) / (2.0 * sc_pixrad(order)));
	return SC_PARTIAL;
}

/*
 * Classify pixel (order, pix).  The pixel is approximated by the cap
 * (centre, sc_pixrad(order)) that contains it, so OUT and IN are always
 * correct; PARTIAL may be returned for pixels that are really OUT or IN.
 * *f_out receives a rough estimate of the fraction of the pixel outside the
 * region (used only to prioritise refinement).
 */
/* the cap test alone: cheap, conservative, used while descending */
/*
 * A composite's class for a cell, from its kids'.  The kids' classes are
 * conservative in one direction only: sc_region_classify() may call a cell IN
 * that is only partly inside (classify_cone_exact() is optimistic there,
 * which costs false positives and never rows), and only its OUT is certain.
 * A plain region needs no more.  Under a NOT, though, a kid's IN becomes the
 * composite's OUT, and an optimistic one would drop the rows of the part of
 * the cell outside the kid.  So the certainty asked of each kid follows the
 * polarity: where the composite's OUT must be certain (the covering), a kid
 * under an even number of negations needs a certain OUT and one under an odd
 * number a certain IN, which sc_region_classify_cap() gives (its cap test is
 * certain both ways).  DIFFERENCE negates its second region.  The cap mode
 * asks both of every kid, for sc_region_classify_cap() itself.
 */
static sc_class
classify_kid(const sc_region *r, int order, int64_t pix, double *f_out, classify_mode m)
{
	if (SC_REGION_IS_COMPOSITE(r))
		return classify_composite(r, order, pix, f_out, m);
	if (m == CLASSIFY_OUT_SOUND)
		return sc_region_classify(r, order, pix, f_out);
	return sc_region_classify_cap(r, order, pix, f_out);
}

static classify_mode
negated(classify_mode m)
{
	return m == CLASSIFY_OUT_SOUND ? CLASSIFY_IN_SOUND
		: m == CLASSIFY_IN_SOUND ? CLASSIFY_OUT_SOUND : CLASSIFY_BOTH_SOUND;
}

static sc_class
flip(sc_class c)
{
	return c == SC_IN ? SC_OUT : c == SC_OUT ? SC_IN : SC_PARTIAL;
}

static sc_class
classify_composite(const sc_region *r, int order, int64_t pix, double *f_out, classify_mode m)
{
	double		fo,
				f = 0;
	sc_class	c,
				a,
				b;

	switch (r->kind)
	{
		case SC_REGION_UNION:
			{
				int			all_out = 1;

				f = 1.0;
				for (int i = 0; i < r->nkids; i++)
				{
					c = classify_kid(&r->kids[i], order, pix, &fo, m);
					if (c == SC_IN)
					{
						*f_out = 0.0;
						return SC_IN;
					}
					if (c != SC_OUT)
						all_out = 0;
					f = fmin(f, fo);
				}
				*f_out = all_out ? 1.0 : f;
				return all_out ? SC_OUT : SC_PARTIAL;
			}
		case SC_REGION_INTERSECTION:
			{
				int			all_in = 1;

				for (int i = 0; i < r->nkids; i++)
				{
					c = classify_kid(&r->kids[i], order, pix, &fo, m);
					if (c == SC_OUT)
					{
						*f_out = 1.0;
						return SC_OUT;
					}
					if (c != SC_IN)
						all_in = 0;
					f = fmax(f, fo);
				}
				*f_out = all_in ? 0.0 : f;
				return all_in ? SC_IN : SC_PARTIAL;
			}
		case SC_REGION_DIFFERENCE:
			{
				double		fa,
							fb;

				a = classify_kid(&r->kids[0], order, pix, &fa, m);
				if (a == SC_OUT)
				{
					*f_out = 1.0;
					return SC_OUT;
				}
				b = classify_kid(&r->kids[1], order, pix, &fb, negated(m));
				if (b == SC_IN)
				{
					*f_out = 1.0;
					return SC_OUT;
				}
				if (a == SC_IN && b == SC_OUT)
				{
					*f_out = 0.0;
					return SC_IN;
				}
				*f_out = fmax(fa, 1.0 - fb);
				return SC_PARTIAL;
			}
		default:
			c = flip(classify_kid(&r->kids[0], order, pix, &fo, negated(m)));
			*f_out = 1.0 - fo;
			return c;
	}
}

sc_class
sc_region_classify_cap(const sc_region *r, int order, int64_t pix, double *f_out)
{
	sc_vec3		c;
	double		rho;

	if (SC_REGION_IS_COMPOSITE(r))
		return classify_composite(r, order, pix, f_out, CLASSIFY_BOTH_SOUND);
	if (SC_REGION_IS_MOC(r))
		return classify_moc(r, order, pix, f_out);
	c = sc_pix2vec(order, pix);
	rho = sc_pixrad(order);

	if (r->kind == SC_REGION_CONE)
		return classify_cap_cone_at(r, order, c, f_out);
	else if (r->nparts > 0)
	{
		/*
		 * Non-convex: a cap that does not reach the boundary ring is wholly
		 * inside or wholly outside, as its centre is.  Only edges whose great
		 * circle passes within the cap (|n.c| <= sin(rho + eps)) can reach it;
		 * the pieces' diagonals are not boundary and play no part.
		 */
		double		s = poly_sin_rho(r, order);
		double		dist = M_PI;
		int			inside;

		for (int i = 0; i < r->nv; i++)
			if (fabs(sc_dot(r->n[i], c)) <= s)
				dist = fmin(dist, arc_dist(c, r->v[i], r->v[(i + 1) % r->nv], r->n[i]));
		inside = sc_region_contains(r, c);
		if (dist > rho + SC_ANG_EPS)
		{
			*f_out = inside ? 0.0 : 1.0;
			return inside ? SC_IN : SC_OUT;
		}
		*f_out = clamp01(0.5 - (inside ? dist : -dist) / (2.0 * rho));
		return SC_PARTIAL;
	}
	else
	{
		double		s = poly_sin_rho(r, order);
		double		mind = 2.0;
		int			all_in = 1;
		double		sd;

		for (int i = 0; i < r->nv; i++)
		{
			double		d = sc_dot(r->n[i], c);

			if (d < -s)
			{
				*f_out = 1.0;
				return SC_OUT;
			}
			if (d < s)
				all_in = 0;
			if (d < mind)
				mind = d;
		}
		if (all_in)
		{
			*f_out = 0.0;
			return SC_IN;
		}
		if (mind >= 0)
			sd = asin(fmin(1.0, mind));
		else
		{
			double		dist = M_PI;

			for (int i = 0; i < r->nv; i++)
				dist = fmin(dist, arc_dist(c, r->v[i], r->v[(i + 1) % r->nv], r->n[i]));
			if (dist > rho + SC_ANG_EPS)
			{
				*f_out = 1.0;
				return SC_OUT;
			}
			sd = -dist;
		}
		*f_out = clamp01(0.5 - sd / (2.0 * rho));
		return SC_PARTIAL;
	}
}

sc_class
sc_region_classify(const sc_region *r, int order, int64_t pix, double *f_out)
{
	if (SC_REGION_IS_COMPOSITE(r))
		return classify_composite(r, order, pix, f_out, CLASSIFY_OUT_SOUND);
	if (SC_REGION_IS_MOC(r))
		return classify_moc(r, order, pix, f_out);
	if (r->kind == SC_REGION_CONE && sc_exact_cells)
		return classify_cone_exact(r, order, pix, f_out);
	return sc_region_classify_cap(r, order, pix, f_out);
}

/*
 * Whether a cell sc_region_classify() calls PARTIAL really meets the region.
 * OUT is a proven bound but a loose one -- a cell is OUT only when the cap
 * around it clears the region, so a cell up to its own radius away can be
 * PARTIAL -- and a MOC or a cell-by-cell overlap test should not report such
 * a cell.  So descend SC_MEET_REFINE orders below it: the cell meets the
 * region if a descendant is IN, or still PARTIAL at the deepest order; it
 * misses it if every descendant there is OUT, which is then certain.  What
 * may still be reported in error is within a descendant's radius of the
 * region, 1/16 of the cell's own.
 */
bool
sc_region_cell_meets(const sc_region *r, int order, int64_t pix)
{
	int			limit = order + SC_MEET_REFINE;
	struct
	{
		int			o;
		int64_t		pix;
	}			stack[3 * SC_MEET_REFINE + 4];
	int			top = 0;

	if (limit > SC_MAX_ORDER)
		limit = SC_MAX_ORDER;
	if (order >= limit)
		return true;
	for (int ch = 3; ch >= 0; ch--)
	{
		stack[top].o = order + 1;
		stack[top++].pix = 4 * pix + ch;
	}
	while (top > 0)
	{
		int			o = stack[--top].o;
		int64_t		p = stack[top].pix;
		double		f;
		sc_class	c = sc_region_classify(r, o, p, &f);

		if (c == SC_IN || (c == SC_PARTIAL && o >= limit))
			return true;
		if (c == SC_PARTIAL)
			for (int ch = 3; ch >= 0; ch--)
			{
				stack[top].o = o + 1;
				stack[top++].pix = 4 * p + ch;
			}
	}
	return false;
}

/*
 * sc_region_classify(...) == SC_OUT, for callers that keep IN and PARTIAL
 * cells alike.  classify_cone_exact() answers OUT only when its OUT condition
 * dcentre - rcell > radius + SC_ANG_EPS holds and its IN test does not fire
 * first.  That condition needs the centre and corners alone, so evaluate it
 * here, with the same vectors, sc_angle() calls and fmax/fmin as that
 * function, and its answer is the answer:
 *
 * - when it fails, the cell is not OUT, and the edge midpoints (most of the
 *   trig) are never computed;
 * - when it holds, the IN test cannot fire.  IN needs every corner within the
 *   radius, but for any corner c_i, angle(centre, c_i) <= rcell + SC_ANG_EPS
 *   (rcell is the largest of them, or sc_pixrad when that is smaller, which
 *   bounds them all), so angle(cone, c_i) >= dcentre - rcell - SC_ANG_EPS >
 *   radius.  So the full classification, which used to be run to confirm,
 *   answers OUT too, and is skipped.
 *
 * rcell itself needs the four corners, and it is bounded on both sides
 * without them: above by sc_pixrad(order), which it is clipped to, and below
 * by cell_min_radius(order).  Where dcentre puts the answer beyond either
 * bound the corners are not computed; most cells a covering's last level
 * tests are decided that way.
 *
 * The answer is identical, not close: `make cover-equiv` (test/cover_equiv.c)
 * compares coverings with and without these shortcuts range for range.
 */

/*
 * A lower bound on rcell for any cell of this order.  A cell lies within the
 * cap of radius rcell around its centre (the bound classify_cone_exact()
 * already rests on), so its area 4 pi / (12 4^order) is at most that cap's,
 * 4 pi sin^2(rcell / 2): rcell >= 2 asin(2^-order / sqrt 12).  sc_pixrad,
 * the clip, is far above it.  Shrunk by 1e-9 so that rounding in the corner
 * angles, ~1e-16 relative, cannot bring them below it.
 */
static double
cell_min_radius(int order)
{
	static double table[SC_MAX_ORDER + 1];
	static int	ready = 0;

	if (!ready)
	{
		for (int k = 0; k <= SC_MAX_ORDER; k++)
			table[k] = 2.0 * asin(ldexp(1.0, -k) / sqrt(12.0)) * (1.0 - 1e-9);
		ready = 1;
	}
	return table[order];
}

static int
cell_is_out_at(const sc_region *r, int order, int64_t pix, sc_vec3 centre)
{
	double		fo;

	if (r->kind == SC_REGION_CONE && sc_exact_cells && r->radius >= 0)
	{
		sc_vec3		c[4];
		double		dcentre = sc_angle(r->center, centre),
					rcell = 0;

		if (dcentre <= r->radius + SC_ANG_EPS)
			return 0;			/* rcell >= 0: the OUT condition cannot hold */
		/* rcell <= sc_pixrad: the condition holds whatever the corners say */
		if (dcentre - sc_pixrad(order) > r->radius + SC_ANG_EPS)
			return 1;
		/* rcell >= cell_min_radius: it fails whatever the corners say */
		if (dcentre - cell_min_radius(order) <= r->radius + SC_ANG_EPS)
			return 0;
		sc_pix_corners(order, pix, c);
		for (int e = 0; e < 4; e++)
			rcell = fmax(rcell, sc_angle(centre, c[e]));
		rcell = fmin(rcell, sc_pixrad(order));
		return dcentre - rcell > r->radius + SC_ANG_EPS;
	}
	return sc_region_classify(r, order, pix, &fo) == SC_OUT;
}

/* distance from p to the region's boundary, 0 if inside (radians) */
double
sc_region_distance(const sc_region *r, sc_vec3 p)
{
	double		d;

	if (r->kind == SC_REGION_CONE)
	{
		d = sc_angle(p, r->center) - r->radius;
		return d > 0 ? d : 0.0;
	}
	if (sc_region_contains(r, p))
		return 0.0;
	d = M_PI;
	for (int i = 0; i < r->nv; i++)
		d = fmin(d, arc_dist(p, r->v[i], r->v[(i + 1) % r->nv], r->n[i]));
	return d;
}

/*
 * A polygon's centre of mass: the direction of the integral of the position
 * vector over it.  Two ways to the same integral, each where it is well
 * conditioned:
 *
 * - By Stokes, half the sum over the edges of arc length times unit edge
 *   normal.  Exact, but the terms are as long as the edges and cancel down
 *   to the area, so the error relative to the polygon's size grows as
 *   1e-16 / size^2: 1e-6 at a hundredth of a degree, worse than useless
 *   below a milliarcsecond.  Used above 0.01 rad, where it is good to
 *   ~1e-13 rad.
 *
 * - In the gnomonic plane at the vertex mean g, the integrand is
 *   (X e1 + Y e2 + g) / (1 + X^2 + Y^2)^2 dX dY, smooth and nearly flat on
 *   a small polygon.  A degree-5 rule (Dunavant, 7 points) on the signed fan
 *   of triangles from g -- valid for a non-convex polygon too -- is exact to
 *   ~size^6 relatively, and works in coordinates of the polygon's own size,
 *   so its rounding is ~1e-16 rad absolute.  Used up to 0.01 rad.
 */
/*
 * The polygon's area moment, the integral of the unit vector over it: its
 * direction is the centroid, its length the area times the mean cosine to
 * that direction.  Large polygons: half the sum of edge length times inward
 * normal (Stokes).  Small ones: (i0, ix, iy) in the frame (g, e1, e2).
 */
static sc_vec3
poly_moment(const sc_region *r)
{
	static const double qw[7] = {0.225, 0.132394152788506, 0.132394152788506, 0.132394152788506,
								 0.125939180544827, 0.125939180544827, 0.125939180544827};
	static const double qa = 0.059715871789770, qb = 0.470142064105115,
				qc = 0.797426985353087, qd = 0.101286507323456;
	const double ql[7][3] = {{1.0 / 3, 1.0 / 3, 1.0 / 3},
							 {qa, qb, qb}, {qb, qa, qb}, {qb, qb, qa},
							 {qc, qd, qd}, {qd, qc, qd}, {qd, qd, qc}};
	sc_vec3		g = {0, 0, 0},
				f[3],
				sum = {0, 0, 0};
	double		size = 0,
				i0 = 0,
				ix = 0,
				iy = 0;
	int			nv = r->nv;

	for (int i = 0; i < nv; i++)
	{
		g.x += r->v[i].x;
		g.y += r->v[i].y;
		g.z += r->v[i].z;
	}
	g = vnormalize(g);
	for (int i = 0; i < nv; i++)
		size = fmax(size, sc_angle(g, r->v[i]));

	if (size > 0.01)
	{
		for (int i = 0; i < nv; i++)
		{
			double		len = sc_angle(r->v[i], r->v[(i + 1) % nv]);

			sum.x += 0.5 * len * r->n[i].x;
			sum.y += 0.5 * len * r->n[i].y;
			sum.z += 0.5 * len * r->n[i].z;
		}
		return sum;
	}

	plane_frame(g, f);
	for (int i = 0; i < nv; i++)
	{
		pt2			p = gnomonic(f, r->v[i]),
					q = gnomonic(f, r->v[(i + 1) % nv]);
		double		a = 0.5 * (p.x * q.y - q.x * p.y);

		for (int k = 0; k < 7; k++)
		{
			double		x = ql[k][1] * p.x + ql[k][2] * q.x,
						y = ql[k][1] * p.y + ql[k][2] * q.y,
						w = 1.0 + x * x + y * y,
						d = a * qw[k] / (w * w);

			i0 += d;
			ix += d * x;
			iy += d * y;
		}
	}
	return (sc_vec3) {i0 * f[0].x + ix * f[1].x + iy * f[2].x,
					  i0 * f[0].y + ix * f[1].y + iy * f[2].y,
					  i0 * f[0].z + ix * f[1].z + iy * f[2].z};
}

static sc_vec3
poly_centroid(const sc_region *r)
{
	return vnormalize(poly_moment(r));
}

sc_vec3
sc_region_centroid(const sc_region *r)
{
	if (SC_REGION_IS_COMPOSITE(r))
	{
		/* no centroid computed: the centre of an enclosing cap stands in */
		sc_vec3		c;
		double		rad;

		sc_region_bounding_cap(r, &c, &rad);
		return c;
	}
	if (r->kind == SC_REGION_CONE || SC_REGION_IS_MOC(r))
		return r->center;		/* a MOC's: the centre of area of its cells */
	return poly_centroid(r);
}

/* the farthest point of a region from p, as an angle (radians) */
static double
region_farthest(const sc_region *r, sc_vec3 p)
{
	double		d = 0;

	sc_vec3		q = {-p.x, -p.y, -p.z};

	if (SC_REGION_IS_COMPOSITE(r))
	{
		/* bounds, not the farthest point: all that a bounding cap needs */
		switch (r->kind)
		{
			case SC_REGION_UNION:
				for (int i = 0; i < r->nkids; i++)
					d = fmax(d, region_farthest(&r->kids[i], p));
				return d;
			case SC_REGION_INTERSECTION:
				d = M_PI;
				for (int i = 0; i < r->nkids; i++)
					d = fmin(d, region_farthest(&r->kids[i], p));
				return d;
			case SC_REGION_DIFFERENCE:
				return region_farthest(&r->kids[0], p);
			default:
				return M_PI;
		}
	}
	if (r->kind == SC_REGION_CONE)
		return sc_angle(p, r->center) + r->radius;
	if (SC_REGION_IS_MOC(r))
		return fmin(M_PI, sc_angle(p, r->center) + r->radius);	/* a bound */

	/*
	 * A polygon: the farthest point is on the boundary unless the polygon
	 * holds p's antipode.  Along one edge the distance from p peaks at a
	 * vertex, or inside the edge where it passes the point of its great
	 * circle farthest from p (p's antipode projected onto the circle) -- the
	 * second only for edges more than 90 degrees from p, so for most
	 * polygons this is the vertex maximum, computed as such.
	 */
	if (sc_region_contains(r, q))
		return M_PI;
	for (int i = 0; i < r->nv; i++)
	{
		sc_vec3		a = r->v[i],
					b = r->v[(i + 1) % r->nv],
					n = r->n[i];
		double		s = sc_dot(n, q);
		sc_vec3		f = {q.x - s * n.x, q.y - s * n.y, q.z - s * n.z};

		d = fmax(d, sc_angle(p, a));
		if (sc_dot(sc_cross(a, f), n) > 0 && sc_dot(sc_cross(f, b), n) > 0)
			d = fmax(d, M_PI - asin(fmin(1.0, fabs(s))));
	}
	return d;
}

/*
 * The smallest cap holding the caps (a, ra) and (b, rb): along the arc from a
 * to b, reaching the far side of each.  A hair wider, so that rounding cannot
 * leave a point of either outside.
 */
static void
cap_merge(sc_vec3 a, double ra, sc_vec3 b, double rb, sc_vec3 *c, double *r)
{
	double		d = sc_angle(a, b);

	if (d + rb <= ra)
	{
		*c = a;
		*r = ra;
		return;
	}
	if (d + ra <= rb)
	{
		*c = b;
		*r = rb;
		return;
	}
	*r = (d + ra + rb) / 2.0;
	if (*r >= M_PI || d < 1e-15)
	{
		*c = a;
		*r = fmin(M_PI, fmax(*r, fmax(ra, rb)));
		return;
	}
	{
		/* the point at angle (r - ra) from a, towards b */
		double		t = *r - ra;
		sc_vec3		u = {b.x - cos(d) * a.x, b.y - cos(d) * a.y, b.z - cos(d) * a.z};

		u = vnormalize(u);
		c->x = cos(t) * a.x + sin(t) * u.x;
		c->y = cos(t) * a.y + sin(t) * u.y;
		c->z = cos(t) * a.z + sin(t) * u.z;
		*c = vnormalize(*c);
		*r = fmin(M_PI, *r * (1.0 + 1e-12) + 1e-15);
	}
}

/*
 * An enclosing cap for a composite: the merge of the kids' for a union; for
 * an intersection the narrowest kid's, which holds it; the first region's for
 * a difference; the sky for a NOT.
 */
static void
composite_bounding_cap(const sc_region *r, sc_vec3 *center, double *radius)
{
	sc_vec3		c;
	double		rad;

	switch (r->kind)
	{
		case SC_REGION_UNION:
			sc_region_bounding_cap(&r->kids[0], center, radius);
			for (int i = 1; i < r->nkids; i++)
			{
				sc_region_bounding_cap(&r->kids[i], &c, &rad);
				cap_merge(*center, *radius, c, rad, center, radius);
			}
			return;
		case SC_REGION_INTERSECTION:
			sc_region_bounding_cap(&r->kids[0], center, radius);
			for (int i = 1; i < r->nkids; i++)
			{
				sc_region_bounding_cap(&r->kids[i], &c, &rad);
				if (rad < *radius)
				{
					*center = c;
					*radius = rad;
				}
			}
			return;
		case SC_REGION_DIFFERENCE:
			sc_region_bounding_cap(&r->kids[0], center, radius);
			return;
		default:
			center->x = 0;
			center->y = 0;
			center->z = 1;
			*radius = M_PI;
			return;
	}
}

void
sc_region_bounding_cap(const sc_region *r, sc_vec3 *center, double *radius)
{
	if (SC_REGION_IS_COMPOSITE(r))
	{
		composite_bounding_cap(r, center, radius);
		return;
	}
	*center = sc_region_centroid(r);
	*radius = (r->kind == SC_REGION_CONE || SC_REGION_IS_MOC(r)) ? r->radius
		: region_farthest(r, *center);
}

/* do the minor arcs a1-a2 and b1-b2 cross? */
static int
arcs_cross(sc_vec3 a1, sc_vec3 a2, sc_vec3 na, sc_vec3 b1, sc_vec3 b2, sc_vec3 nb)
{
	double		d1 = sc_dot(na, b1),
				d2 = sc_dot(na, b2),
				e1 = sc_dot(nb, a1),
				e2 = sc_dot(nb, a2);
	sc_vec3		x;
	double		nn;

	if (d1 * d2 > 0 || e1 * e2 > 0)
		return 0;				/* both endpoints on one side of the other's plane */
	x = sc_cross(na, nb);
	nn = sqrt(sc_dot(x, x));
	if (nn < 1e-15)
		return 0;				/* coincident great circles: treated as no crossing */
	x.x /= nn;
	x.y /= nn;
	x.z /= nn;
	/* one of +-x is the crossing; it must lie inside both arcs */
	for (int s = 0; s < 2; s++)
	{
		sc_vec3		p = s ? (sc_vec3) {-x.x, -x.y, -x.z} : x;

		if (sc_dot(sc_cross(a1, p), na) >= 0 && sc_dot(sc_cross(p, a2), na) >= 0 &&
			sc_dot(sc_cross(b1, p), nb) >= 0 && sc_dot(sc_cross(p, b2), nb) >= 0)
			return 1;
	}
	return 0;
}

/*
 * a inside b, b a non-convex polygon.  A cone is inside when its centre is
 * and no boundary edge of b comes nearer the centre than the radius.  A
 * polygon is inside when its vertices are and none of its edges leaves b:
 * all of a then lies in b's hemisphere, so each edge of a is a straight
 * segment in b's gnomonic plane.  Cut it wherever it meets b's boundary
 * (crossing, touching or running along it); between two cuts the edge is
 * wholly in or wholly out, as the midpoint shows.  Extra cuts are harmless,
 * so near-misses count as meetings.
 */
static int
contained_in_nonconvex(const sc_region *a, const sc_region *b)
{
	const sc_vec3 *f = b->frame;
	double	   *t;
	int			ok = 1;

	if (a->kind == SC_REGION_CONE)
	{
		if (!sc_region_contains(b, a->center))
			return 0;
		for (int j = 0; j < b->nv; j++)
			if (arc_dist(a->center, b->v[j], b->v[(j + 1) % b->nv], b->n[j]) < a->radius)
				return 0;
		return 1;
	}
	for (int i = 0; i < a->nv; i++)
		if (!sc_region_contains(b, a->v[i]) || sc_dot(a->v[i], f[0]) <= 0)
			return 0;

	t = SC_MALLOC(sizeof(double) * (2 * b->nv + 2));
	for (int i = 0; i < a->nv && ok; i++)
	{
		pt2			P = gnomonic(f, a->v[i]),
					Q = gnomonic(f, a->v[(i + 1) % a->nv]),
					u = {Q.x - P.x, Q.y - P.y};
		double		uu = u.x * u.x + u.y * u.y;
		int			nt = 0;
		const double slack = 1e-9;

		t[nt++] = 0.0;
		t[nt++] = 1.0;
		for (int j = 0; j < b->nv; j++)
		{
			pt2			C = gnomonic(f, b->v[j]),
						D = gnomonic(f, b->v[(j + 1) % b->nv]),
						w = {D.x - C.x, D.y - C.y},
						cp = {C.x - P.x, C.y - P.y};
			double		den = u.x * w.y - u.y * w.x,
						scale = sqrt(uu * (w.x * w.x + w.y * w.y));

			if (fabs(den) > 1e-12 * scale)
			{
				double		tt = (cp.x * w.y - cp.y * w.x) / den,
							ss = (cp.x * u.y - cp.y * u.x) / den;

				if (tt > -slack && tt < 1 + slack && ss > -slack && ss < 1 + slack)
					t[nt++] = fmin(1.0, fmax(0.0, tt));
			}
			else
			{
				/* parallel, perhaps collinear: cut at b's endpoints along a's edge */
				double		tc = (cp.x * u.x + cp.y * u.y) / uu,
							td = ((D.x - P.x) * u.x + (D.y - P.y) * u.y) / uu;

				if (tc > 0 && tc < 1)
					t[nt++] = tc;
				if (td > 0 && td < 1)
					t[nt++] = td;
			}
		}

		/* insertion sort: nt is small */
		for (int k = 1; k < nt; k++)
		{
			double		x = t[k];
			int			m = k - 1;

			for (; m >= 0 && t[m] > x; m--)
				t[m + 1] = t[m];
			t[m + 1] = x;
		}
		for (int k = 0; k + 1 < nt && ok; k++)
		{
			double		mid = 0.5 * (t[k] + t[k + 1]);

			if (t[k + 1] - t[k] <= 1e-15)
				continue;
			if (!sc_region_contains(b, gnomonic_inv(f, (pt2) {P.x + mid * u.x, P.y + mid * u.y})))
				ok = 0;
		}
	}
	SC_FREE(t);
	return ok;
}

/* ADQL CONTAINS: is every point of a also in b? (cones and polygons) */
static int
prim_contains_region(const sc_region *a, const sc_region *b)
{
	if (a->kind == SC_REGION_CONE && a->radius < 0)
		return 1;				/* the empty region is inside anything */
	if (b->kind == SC_REGION_CONE)
		return region_farthest(a, b->center) <= b->radius;
	if (b->nparts > 0)
		return contained_in_nonconvex(a, b);

	/* b is a convex polygon (a may be non-convex: its edges join its vertices) */
	if (a->kind == SC_REGION_CONE)
	{
		if (!sc_region_contains(b, a->center))
			return 0;
		for (int i = 0; i < b->nv; i++)
			if (asin(fmin(1.0, sc_dot(b->n[i], a->center))) < a->radius)
				return 0;
		return 1;
	}
	for (int i = 0; i < a->nv; i++)
		if (!sc_region_contains(b, a->v[i]))
			return 0;
	return 1;					/* b convex: a's vertices inside is enough */
}

/* ADQL INTERSECTS: do a and b share any point? (cones and polygons) */
static int
prim_overlaps(const sc_region *a, const sc_region *b)
{
	if ((a->kind == SC_REGION_CONE && a->radius < 0) ||
		(b->kind == SC_REGION_CONE && b->radius < 0))
		return 0;
	if (a->kind == SC_REGION_CONE && b->kind == SC_REGION_CONE)
		return sc_angle(a->center, b->center) <= a->radius + b->radius;
	if (a->kind == SC_REGION_CONE)
		return sc_region_distance(b, a->center) <= a->radius;
	if (b->kind == SC_REGION_CONE)
		return sc_region_distance(a, b->center) <= b->radius;

	/* two simple polygons: a vertex inside the other, or crossing edges */
	for (int i = 0; i < a->nv; i++)
		if (sc_region_contains(b, a->v[i]))
			return 1;
	for (int i = 0; i < b->nv; i++)
		if (sc_region_contains(a, b->v[i]))
			return 1;
	for (int i = 0; i < a->nv; i++)
		for (int j = 0; j < b->nv; j++)
			if (arcs_cross(a->v[i], a->v[(i + 1) % a->nv], a->n[i],
						   b->v[j], b->v[(j + 1) % b->nv], b->n[j]))
				return 1;
	return 0;
}

/* ------------------------------------------------------------------ */
/* region against region, for composites                              */
/* ------------------------------------------------------------------ */

/*
 * Cells finer than this are not examined: the emptiness test below is
 * decided to SC_REL_TOL of the radius of the smallest cone or polygon in
 * either region, and never finer than an order-SC_EMPTY_MAX_ORDER cell
 * (about 0.01 arcsec).
 */
#define SC_REL_TOL 1e-4
#define SC_EMPTY_MAX_ORDER 24
#define SC_EMPTY_BUDGET 2000000

/*
 * Does z hold no point?  Cells are refined breadth first under the classes
 * of sc_region_classify_cap(), which are sound both ways for a composite: an
 * IN cell, or a cell whose centre the exact membership test puts inside, is a
 * point of z, and OUT cells hold none.  What is left PARTIAL without a point
 * found when the cells reach max_order -- a boundary shared, or regions that
 * meet in less than a cell -- counts as empty.
 */
static int
region_is_empty(const sc_region *z, int max_order)
{
	typedef struct
	{
		int64_t		pix;
		int			order;
	} qcell;
	int			cap = 1024,
				head = 0,
				tail = 0,
				steps = 0;
	qcell	   *q = SC_MALLOC(sizeof(qcell) * cap);
	int			empty = 1;

	for (int f = 0; f < 12; f++)
		q[tail++] = (qcell) {f, 0};
	while (head < tail)
	{
		qcell		c = q[head++];
		double		fo;
		sc_class	cls = sc_region_classify_cap(z, c.order, c.pix, &fo);

		if (cls == SC_OUT)
			continue;
		if (cls == SC_IN || sc_region_contains(z, sc_pix2vec(c.order, c.pix)))
		{
			empty = 0;
			break;
		}
		if (c.order >= max_order || ++steps > SC_EMPTY_BUDGET)
			continue;
		if (head > cap / 2)
		{
			memmove(q, q + head, sizeof(qcell) * (tail - head));
			tail -= head;
			head = 0;
		}
		if (tail + 4 > cap)
		{
			cap *= 2;
			q = SC_REALLOC(q, sizeof(qcell) * cap);
		}
		for (int k = 0; k < 4; k++)
			q[tail++] = (qcell) {4 * c.pix + k, c.order + 1};
	}
	SC_FREE(q);
	return empty;
}

/*
 * The radius of the smallest cone or polygon in r: the scale of its finest
 * feature.  Not r's own bounding cap, which is the whole sky for a NOT.
 */
static double
smallest_piece(const sc_region *r)
{
	sc_vec3		c;
	double		rad = M_PI;

	if (SC_REGION_IS_MOC(r))
		return sc_pixrad(r->moc_order);	/* its finest cell */
	if (!SC_REGION_IS_COMPOSITE(r))
	{
		sc_region_bounding_cap(r, &c, &rad);
		return fmax(rad, 0);
	}
	for (int i = 0; i < r->nkids; i++)
		rad = fmin(rad, smallest_piece(&r->kids[i]));
	return rad;
}

/* the order whose cells are about SC_REL_TOL of the smallest piece of either */
static int
empty_test_order(const sc_region *a, const sc_region *b)
{
	double		tol = SC_REL_TOL * fmin(smallest_piece(a), smallest_piece(b));
	int			k = 0;

	while (k < SC_EMPTY_MAX_ORDER && sc_pixrad(k) > tol)
		k++;
	return k;
}

/* a and b, or a and the rest of the sky outside b, as one region for the test */
static int
meet_is_empty(const sc_region *a, const sc_region *b, int negate_b)
{
	sc_region	nb = {0},
				z = {0};
	sc_region	kids[2];

	kids[0] = *a;
	if (negate_b)
	{
		nb.kind = SC_REGION_NOT;
		nb.nkids = 1;
		nb.kids = (sc_region *) b;
		kids[1] = nb;
	}
	else
		kids[1] = *b;
	z.kind = SC_REGION_INTERSECTION;
	z.nkids = 2;
	z.kids = kids;
	return region_is_empty(&z, empty_test_order(a, b));
}

static int	region_meets(const sc_region *a, const sc_region *b);
static int	region_within(const sc_region *a, const sc_region *b);

/*
 * The answer from the operands, where the operator decides it; the
 * emptiness test otherwise.  Every rule below is an identity of sets, so it is
 * as exact as the operands' own answers.
 */
static int
composite_overlaps(const sc_region *a, const sc_region *b)
{
	if (!SC_REGION_IS_COMPOSITE(a))
	{
		const sc_region *t = a;

		a = b;
		b = t;
	}
	switch (a->kind)
	{
		case SC_REGION_UNION:
			for (int i = 0; i < a->nkids; i++)
				if (region_meets(&a->kids[i], b))
					return 1;
			return 0;
		case SC_REGION_NOT:
			/* b meets the rest of the sky unless it lies inside a's operand */
			return !region_within(b, &a->kids[0]);
		case SC_REGION_INTERSECTION:
			for (int i = 0; i < a->nkids; i++)
				if (!region_meets(&a->kids[i], b))
					return 0;
			break;
		case SC_REGION_DIFFERENCE:
			if (!region_meets(&a->kids[0], b))
				return 0;
			if (region_within(b, &a->kids[1]))
				return 0;		/* b lies in the hole */
			if (!region_meets(&a->kids[1], b))
				return 1;		/* b meets the first and misses the hole */
			break;
		default:
			break;
	}
	return !meet_is_empty(a, b, 0);
}

static int
composite_contains_region(const sc_region *a, const sc_region *b)
{
	if (a->kind == SC_REGION_UNION)
	{
		for (int i = 0; i < a->nkids; i++)
			if (!region_within(&a->kids[i], b))
				return 0;
		return 1;
	}
	if (b->kind == SC_REGION_INTERSECTION)
	{
		for (int i = 0; i < b->nkids; i++)
			if (!region_within(a, &b->kids[i]))
				return 0;
		return 1;
	}
	if (b->kind == SC_REGION_NOT)
		return !region_meets(a, &b->kids[0]);
	if (b->kind == SC_REGION_DIFFERENCE)
		return region_within(a, &b->kids[0]) &&
			!region_meets(a, &b->kids[1]);

	/* sufficient conditions; the emptiness test decides the rest */
	if (a->kind == SC_REGION_INTERSECTION)
		for (int i = 0; i < a->nkids; i++)
			if (region_within(&a->kids[i], b))
				return 1;
	if (a->kind == SC_REGION_DIFFERENCE && region_within(&a->kids[0], b))
		return 1;
	if (b->kind == SC_REGION_UNION)
		for (int i = 0; i < b->nkids; i++)
			if (region_within(a, &b->kids[i]))
				return 1;
	return meet_is_empty(a, b, 1);
}

/* every point of a in b, an empty a included (the rules above need that) */
static int
region_within(const sc_region *a, const sc_region *b)
{
	if (SC_REGION_IS_MOC(a) && SC_REGION_IS_MOC(b))
		return moc_within_moc(a, b);
	if (SC_REGION_IS_COMPOSITE(a) || SC_REGION_IS_COMPOSITE(b) ||
		SC_REGION_IS_MOC(a) || SC_REGION_IS_MOC(b))
		return composite_contains_region(a, b);
	return prim_contains_region(a, b);
}

static int
region_meets(const sc_region *a, const sc_region *b)
{
	if (SC_REGION_IS_MOC(a) && SC_REGION_IS_MOC(b))
		return moc_meets_moc(a, b);
	if (SC_REGION_IS_COMPOSITE(a) || SC_REGION_IS_COMPOSITE(b) ||
		SC_REGION_IS_MOC(a) || SC_REGION_IS_MOC(b))
		return composite_overlaps(a, b);
	return prim_overlaps(a, b);
}

/*
 * ADQL CONTAINS: is every point of a also in b?  A composite can be empty (an
 * intersection of pieces that do not meet), and an empty one is contained in
 * nothing, as PostGIS has it for an empty geometry: otherwise it would be
 * inside every region, which no index on the regions could find.
 */
int
sc_region_contains_region(const sc_region *a, const sc_region *b)
{
	if (!region_within(a, b))
		return 0;
	if (SC_REGION_IS_MOC(a))
		return a->nmoc > 0;
	if (SC_REGION_IS_COMPOSITE(a))
		return !region_is_empty(a, empty_test_order(a, a));
	return 1;
}

/* ADQL INTERSECTS: do a and b share any point? */
int
sc_region_overlaps(const sc_region *a, const sc_region *b)
{
	return region_meets(a, b);
}

/* ------------------------------------------------------------------ */
/* area and moment of a composite, over cells                         */
/* ------------------------------------------------------------------ */

/*
 * Straddling cells are refined to SC_INT_EDGE of the region's size and then
 * counted by sample points; cells inside are summed whole once they are
 * SC_INT_INSIDE of it (finer, a cell's centre stands for its own centroid
 * well enough for the moment).  HEALPix cells have equal areas, so the area
 * of those inside is exact; the error is bounded by the straddling cells,
 * whose area is returned as *err.
 *
 * A straddling cell is not counted by its centre: HEALPix centres lie in rows
 * of constant latitude and, near the equator, in columns of constant
 * longitude too, so a polygon edge along a line of constant RA or Dec (any
 * BOX) has every cell along it err the same way, by up to half a row, and
 * the errors add up instead of cancelling (0.09% for two overlapping 0.1 deg
 * boxes, against 1e-5 for the same boxes turned by a few degrees).  Each of
 * its four children is sampled instead at a descendant SC_INT_JITTER orders
 * down, picked by a hash of the cell: as likely anywhere in the child as the
 * child's area says, so the errors are unbiased and do cancel.
 */
#define SC_INT_EDGE 3e-3
#define SC_INT_INSIDE 0.05
#define SC_INT_MAX_ORDER 24
#define SC_INT_BUDGET 8000000
#define SC_INT_JITTER 5

/* the centre of a pseudo-random descendant of (order, pix), m orders down */
static sc_vec3
jitter_point(int order, int64_t pix, int m)
{
	uint64_t	h = (uint64_t) pix * 0x9E3779B97F4A7C15ULL + (uint64_t) order;

	h ^= h >> 33;
	h *= 0xff51afd7ed558ccdULL;
	h ^= h >> 33;
	h *= 0xc4ceb9fe1a85ec53ULL;
	h ^= h >> 33;
	return sc_pix2vec(order + m, (pix << (2 * m)) + (int64_t) (h & (((uint64_t) 1 << (2 * m)) - 1)));
}

static void
integrate_cells(const sc_region *z, double *area, sc_vec3 *moment, double *err)
{
	typedef struct
	{
		int64_t		pix;
		int			order;
		int			in;			/* known inside: its parent was */
	} icell;
	sc_vec3		bc;
	double		R;
	int			kb = 0,
				ki = 0,
				cap = 4096,
				head = 0,
				tail = 0;
	long		steps = 0;
	icell	   *q = SC_MALLOC(sizeof(icell) * cap);
	double		a = 0,
				e = 0;
	sc_vec3		m = {0, 0, 0};

	sc_region_bounding_cap(z, &bc, &R);
	R = fmax(R, 1e-12);
	while (kb < SC_INT_MAX_ORDER && sc_pixrad(kb) > SC_INT_EDGE * R)
		kb++;
	while (ki < kb && sc_pixrad(ki) > SC_INT_INSIDE * R)
		ki++;

	for (int f = 0; f < 12; f++)
		q[tail++] = (icell) {f, 0, 0};
	while (head < tail)
	{
		icell		c = q[head++];
		double		fo,
					ca = M_PI / (3.0 * (double) ((int64_t) 1 << (2 * c.order)));
		sc_class	cls = c.in ? SC_IN : sc_region_classify_cap(z, c.order, c.pix, &fo);
		int			split;

		if (cls == SC_OUT)
			continue;
		split = (cls == SC_IN) ? c.order < ki : c.order < kb;
		if (split && ++steps > SC_INT_BUDGET)
			split = 0;			/* out of budget: count it here */
		if (!split)
		{
			sc_vec3		v = sc_pix2vec(c.order, c.pix);

			if (cls != SC_IN)
			{
				/* four children, each by a point anywhere in it (see above) */
				int			mj = Min(SC_INT_JITTER, SC_MAX_ORDER - c.order - 1);

				e += ca;
				for (int k = 0; k < 4; k++)
				{
					int64_t		kid = 4 * c.pix + k;
					sc_vec3		w = mj > 0 ? jitter_point(c.order + 1, kid, mj)
						: sc_pix2vec(c.order + 1, kid);

					if (sc_region_contains(z, w))
					{
						a += ca / 4;
						m.x += ca / 4 * w.x;
						m.y += ca / 4 * w.y;
						m.z += ca / 4 * w.z;
					}
				}
				continue;
			}
			a += ca;
			m.x += ca * v.x;
			m.y += ca * v.y;
			m.z += ca * v.z;
			continue;
		}
		if (head > cap / 2)
		{
			memmove(q, q + head, sizeof(icell) * (tail - head));
			tail -= head;
			head = 0;
		}
		if (tail + 4 > cap)
		{
			cap *= 2;
			q = SC_REALLOC(q, sizeof(icell) * cap);
		}
		for (int k = 0; k < 4; k++)
			q[tail++] = (icell) {4 * c.pix + k, c.order + 1, cls == SC_IN};
	}
	SC_FREE(q);
	*area = a;
	*moment = m;
	*err = e;
}

void
sc_region_integrate(const sc_region *r, double *area, sc_vec3 *moment, double *err)
{
	/*
	 * More than a hemisphere (a NOT, a union of large regions): integrate the
	 * rest of the sky, which is smaller and has a smaller bounding cap, and
	 * take it from the sphere's (area 4 pi, moment 0).
	 */
	if (r->area > 2 * M_PI)
	{
		sc_region	nr = {0};

		nr.kind = SC_REGION_NOT;
		nr.nkids = 1;
		nr.kids = (sc_region *) r;
		nr.area = fmax(0, 4 * M_PI - r->area);
		if (r->kind == SC_REGION_NOT)
			integrate_cells(&r->kids[0], area, moment, err);
		else
			integrate_cells(&nr, area, moment, err);
		*area = 4 * M_PI - *area;
		moment->x = -moment->x;
		moment->y = -moment->y;
		moment->z = -moment->z;
		return;
	}
	integrate_cells(r, area, moment, err);
}

/* ------------------------------------------------------------------ */
/* area and moment of a composite, exactly, from its boundary         */
/* ------------------------------------------------------------------ */

/*
 * A composite of cones and polygons is bounded by arcs of its pieces'
 * boundaries: arcs of small circles (a cone's edge) and of great circles (a
 * polygon's).  So its area and moment follow exactly from those arcs, by
 * Stokes' theorem on the sphere:
 *
 *   area   = sum over the boundary arcs a->b of the signed area of the
 *            triangle (P, a, b), plus, for a small-circle arc, the segment
 *            between the arc and the great circle through a and b;
 *   moment = 1/2 the integral of (x - P) x dx around the boundary,
 *
 * with the region on the left of each arc and P any point whose antipode is
 * outside the region (the centre of its bounding cap, when that is smaller
 * than a hemisphere).  Measuring from P keeps every term the size of the
 * region rather than of the sphere.
 *
 * Which arcs bound the composite is found without building its outline: every
 * piece's boundary is cut wherever another piece's boundary crosses it or a
 * vertex of another piece lies on it, and between two cuts the arc is
 * boundary all along or nowhere.  Its midpoint decides, by the operators
 * themselves: the composite is evaluated with this piece inside (the arc's
 * left) and outside (its right), every other piece as the exact point test
 * finds it at the midpoint.  If the two differ, the arc is boundary, kept
 * forwards or backwards.  No point is offset to either side, so arcs as close
 * as the arithmetic resolves are told apart, and no operator is special: any
 * nesting of UNION, INTERSECTION, DIFFERENCE and NOT works the same.
 *
 * Boundaries that run together are where this needs care, and they are the
 * common case: tiles sharing an edge, a mask flush with a field's edge, the
 * same circle twice.  Two curves within SC_BND_EPS (20 uas) of each other
 * all along are taken as one circle, with their insides on the same side or
 * on opposite sides; along it each such piece is inside on its own side, and
 * the arc is given once, by the first of them.  Two crossings so close that
 * the curves part by less than SC_BND_TOUCH between them are a touch, not a
 * crossing (tangent circles, a circle inscribed in a box): which side the
 * sliver between them lies on is beyond the point tests, and it has no area
 * worth the name.  So the area is exact to rounding, except that edges
 * within 20 uas of one another are measured as on one line: below 1e-7 of
 * the pieces' area in the tests.
 *
 * Regions larger than a hemisphere, smaller than SC_BND_MIN_R across, or
 * with a MOC (whose edges are cell edges) are integrated over cells instead.
 */
#define SC_BND_EPS 1e-10
#define SC_BND_TOUCH 1e-14
#define SC_BND_MIN_R 1e-7

typedef struct
{
	sc_vec3		c,				/* pole: a cone's centre, an edge's inward normal */
				e1,
				e2;				/* x(t) = k c + s (cos t e1 + sin t e2) */
	double		k,
				s,				/* cos and sin of the circle's angular radius */
				omk,			/* 1 - k, computed without cancellation */
				rho,			/* the radius itself */
				len;			/* the arc runs over t in [0, len] */
	int			great;			/* a polygon edge (k = 0) */
	sc_vec3		ve;				/* an edge's end (e1 is its start) */
	int			leaf;			/* the piece it bounds */
	sc_vec3		bc;				/* a cap holding the arc */
	double		br;
} bnd_curve;

typedef struct
{
	const sc_region **leaf;
	int			n,
				cap;
} bnd_leaves;

/* the primitives of a composite; 0 if one is a MOC */
static int
bnd_collect(const sc_region *z, bnd_leaves *L)
{
	if (SC_REGION_IS_COMPOSITE(z))
	{
		for (int i = 0; i < z->nkids; i++)
			if (!bnd_collect(&z->kids[i], L))
				return 0;
		return 1;
	}
	if (SC_REGION_IS_MOC(z))
		return 0;
	if (L->n == L->cap)
	{
		L->cap = L->cap ? 2 * L->cap : 16;
		L->leaf = L->leaf ? SC_REALLOC(L->leaf, sizeof(*L->leaf) * L->cap)
			: SC_MALLOC(sizeof(*L->leaf) * L->cap);
	}
	L->leaf[L->n++] = z;
	return 1;
}

static inline sc_vec3
bnd_point(const bnd_curve *q, double t)
{
	double		ct = cos(t),
				st = sin(t);

	return vnormalize((sc_vec3) {
		q->k * q->c.x + q->s * (ct * q->e1.x + st * q->e2.x),
			q->k * q->c.y + q->s * (ct * q->e1.y + st * q->e2.y),
			q->k * q->c.z + q->s * (ct * q->e1.z + st * q->e2.z)});
}

/* where along q the point x (on q's circle) lies, or -1 if off the arc */
static double
bnd_param(const bnd_curve *q, sc_vec3 x)
{
	double		t = atan2(sc_dot(x, q->e2), sc_dot(x, q->e1));

	if (!q->great)
		return t < 0 ? t + 2 * M_PI : t;
	if (t < -2 * SC_BND_EPS || t > q->len + 2 * SC_BND_EPS)
		return -1;
	return fmin(fmax(t, 0), q->len);
}

/*
 * The points where two circles cross: 0 or 2.  From the triangle (p's pole,
 * q's pole, crossing), whose sides are the two radii and the poles' distance:
 * its angle at p's pole by the half-angle formula, which stays exact for
 * small circles where solving the two planes' equations cancels.
 */
static int
bnd_cross(const bnd_curve *p, const bnd_curve *q, sc_vec3 x[2])
{
	double		d = sc_angle(p->c, q->c),
				sa,
				sb,
				sc,
				ss,
				phi,
				cp,
				sp;
	sc_vec3		dv,
				u,
				w;

	if (d < 1e-12 || d > M_PI - 1e-12)
		return 0;				/* one circle's plane, or parallel ones */
	sa = sin((q->rho + d - p->rho) / 2);	/* sin(s - p's radius) */
	sb = sin((p->rho + q->rho - d) / 2);	/* sin(s - d) */
	sc = sin((p->rho + d - q->rho) / 2);	/* sin(s - q's radius) */
	ss = sin((p->rho + q->rho + d) / 2);	/* sin(s) */
	if (!(sa >= 0 && sb >= 0 && sc > 0 && ss > 0))
		return 0;				/* too far apart, or one inside the other */
	phi = 2 * atan2(sqrt(sa * sb), sqrt(ss * sc));
	cp = cos(phi);
	sp = sin(phi);
	dv = (sc_vec3) {q->c.x - p->c.x, q->c.y - p->c.y, q->c.z - p->c.z};
	u = vnormalize((sc_vec3) {dv.x - sc_dot(dv, p->c) * p->c.x,
		dv.y - sc_dot(dv, p->c) * p->c.y,
	dv.z - sc_dot(dv, p->c) * p->c.z});
	w = sc_cross(p->c, u);
	for (int s = 0; s < 2; s++)
	{
		double		g = s ? -sp : sp;

		x[s] = vnormalize((sc_vec3) {p->k * p->c.x + p->s * (cp * u.x + g * w.x),
			p->k * p->c.y + p->s * (cp * u.y + g * w.y),
		p->k * p->c.z + p->s * (cp * u.z + g * w.z)});
	}
	return 2;
}

/*
 * How far apart two circles get between two crossings close together: from
 * the midpoint of p's arc between them to q's circle.  Below SC_BND_TOUCH
 * the circles touch rather than cross: whether that arc is inside q is
 * beyond the point tests, and the sliver between them is nothing.
 */
static double
bnd_gap(const bnd_curve *p, const bnd_curve *q, const sc_vec3 x[2])
{
	sc_vec3		h = {x[0].x + x[1].x, x[0].y + x[1].y, x[0].z + x[1].z},
				w;

	w = vnormalize((sc_vec3) {h.x - sc_dot(h, p->c) * p->c.x, h.y - sc_dot(h, p->c) * p->c.y,
	h.z - sc_dot(h, p->c) * p->c.z});
	h = vnormalize((sc_vec3) {p->k * p->c.x + p->s * w.x, p->k * p->c.y + p->s * w.y,
	p->k * p->c.z + p->s * w.z});
	return fabs(sc_angle(h, q->c) - q->rho);
}

/*
 * Whether piece r holds p, without the slack sc_region_contains() allows for
 * points on an edge: a point the arc tests is never on another piece's
 * boundary (each arc is cut where others cross it, and boundaries on the
 * very same circle are dealt with apart), but it may lie within 1e-12 of one
 * where two edges run nearly together.  A non-convex polygon by the crossing
 * number of its ring in its gnomonic plane, which needs no diagonals.
 */
static int
bnd_leaf_in(const sc_region *r, sc_vec3 p)
{
	const sc_vec3 *f = r->frame;
	double		px,
				py,
				w;
	int			in = 0;

	if (r->kind == SC_REGION_CONE)
		return r->radius >= 0 &&
			(r->radius >= M_PI || sc_chord2(p, r->center) < 4.0 * pow(sin(r->radius / 2.0), 2));
	if (r->nparts == 0)
	{
		for (int i = 0; i < r->nv; i++)
			if (sc_dot(r->n[i], p) < 0)
				return 0;
		return 1;
	}
	w = sc_dot(p, f[0]);
	if (w <= 0)
		return 0;
	px = sc_dot(p, f[1]) / w;
	py = sc_dot(p, f[2]) / w;
	for (int i = 0, j = r->nv - 1; i < r->nv; j = i++)
	{
		double		wi = sc_dot(r->v[i], f[0]),
					wj = sc_dot(r->v[j], f[0]),
					xi = sc_dot(r->v[i], f[1]) / wi,
					yi = sc_dot(r->v[i], f[2]) / wi,
					xj = sc_dot(r->v[j], f[1]) / wj,
					yj = sc_dot(r->v[j], f[2]) / wj;

		if ((yi > py) != (yj > py) && px < xi + (py - yi) * (xj - xi) / (yj - yi))
			in = !in;
	}
	return in;
}

/* a composite's value from its pieces' (in[], in the order bnd_collect() lists them) */
static int
bnd_eval(const sc_region *z, const signed char *in, int *k)
{
	int			v,
				w;

	if (!SC_REGION_IS_COMPOSITE(z))
		return in[(*k)++];
	switch (z->kind)
	{
		case SC_REGION_UNION:
			v = 0;
			for (int i = 0; i < z->nkids; i++)
				v |= bnd_eval(&z->kids[i], in, k);
			return v;
		case SC_REGION_INTERSECTION:
			v = 1;
			for (int i = 0; i < z->nkids; i++)
				v &= bnd_eval(&z->kids[i], in, k);
			return v;
		case SC_REGION_DIFFERENCE:
			v = bnd_eval(&z->kids[0], in, k);
			w = bnd_eval(&z->kids[1], in, k);
			return v && !w;
		default:
			return !bnd_eval(&z->kids[0], in, k);
	}
}

/*
 * Whether curves p and q are one circle: +1 with their insides on the same
 * side, -1 on opposite sides (two polygons' edges along one great circle),
 * 0 if not.  One circle when they lie within SC_BND_EPS of each other: an
 * edge's ends on the other's great circle and the other's ends on its own,
 * or two small circles whose centres and radii differ by less together.  Not
 * by their normals, which an edge of length l carries only to ~1e-16 / l.
 */
static int
bnd_same_circle(const bnd_curve *p, const bnd_curve *q)
{
	if (p->great != q->great)
		return 0;
	if (p->great)
	{
		if (fabs(sc_dot(q->e1, p->c)) >= SC_BND_EPS || fabs(sc_dot(q->ve, p->c)) >= SC_BND_EPS ||
			fabs(sc_dot(p->e1, q->c)) >= SC_BND_EPS || fabs(sc_dot(p->ve, q->c)) >= SC_BND_EPS)
			return 0;
		return sc_dot(p->c, q->c) > 0 ? 1 : -1;
	}
	return (sc_angle(p->c, q->c) + fabs(p->rho - q->rho) < SC_BND_EPS) ? 1 : 0;
}

/* the signed area of the spherical triangle (p, a, b), from differences */
static inline double
bnd_tri(sc_vec3 p, sc_vec3 a, sc_vec3 b)
{
	sc_vec3		pa = {a.x - p.x, a.y - p.y, a.z - p.z},
				pb = {b.x - p.x, b.y - p.y, b.z - p.z};

	return 2 * atan2(sc_dot(p, sc_cross(pa, pb)),
					 1 + sc_dot(p, a) + sc_dot(p, b) + sc_dot(a, b));
}

/* t - sin t, without cancellation for small t */
static inline double
bnd_tms(double t)
{
	double		t2 = t * t;

	if (t > 1e-2)
		return t - sin(t);
	return t * t2 / 6 * (1 - t2 / 20 * (1 - t2 / 42));
}

static int
dbl_cmp(const void *a, const void *b)
{
	double		x = *(const double *) a,
				y = *(const double *) b;

	return x < y ? -1 : x > y;
}

/* add t to a growable list */
static void
bnd_push(double **t, int *n, int *cap, double v)
{
	if (*n == *cap)
	{
		*cap *= 2;
		*t = SC_REALLOC(*t, sizeof(double) * *cap);
	}
	(*t)[(*n)++] = v;
}

/*
 * Area and moment of composite z from its boundary, as above; 0 when z is not
 * one this measures (then nothing is written).
 */
static int
boundary_measure(const sc_region *z, double *area, sc_vec3 *moment)
{
	bnd_leaves	L = {0};
	bnd_curve  *cv = NULL;
	double	   *ts = NULL;
	signed char *lin = NULL,
			   *twin = NULL;
	char	   *near = NULL,
			   *lmeet = NULL;
	sc_vec3    *lc = NULL;
	double	   *lr = NULL,
			   *lcos = NULL;
	int		   *lfirst = NULL;
	int			ncv = 0,
				tcap = 16,
				ok = 0;
	sc_vec3		P;
	double		R,
				a = 0;
	sc_vec3		m = {0, 0, 0};

	sc_region_bounding_cap(z, &P, &R);
	if (!(R >= SC_BND_MIN_R && R < M_PI / 2 - 1e-3) || !bnd_collect(z, &L))
		goto done;

	/* every piece's boundary, as arcs of circles; a cap round each piece */
	for (int i = 0; i < L.n; i++)
	{
		const sc_region *r = L.leaf[i];

		if (r->kind == SC_REGION_CONE)
			ncv++;
		else
			ncv += r->nv;
	}
	cv = SC_MALLOC(sizeof(bnd_curve) * (ncv + 1));
	lc = SC_MALLOC(sizeof(sc_vec3) * L.n);
	lr = SC_MALLOC(sizeof(double) * L.n);
	lcos = SC_MALLOC(sizeof(double) * L.n);
	lfirst = SC_MALLOC(sizeof(int) * (L.n + 1));
	ncv = 0;
	for (int i = 0; i < L.n; i++)
	{
		const sc_region *r = L.leaf[i];

		lfirst[i] = ncv;
		if (r->kind == SC_REGION_CONE)
		{
			lc[i] = r->center;
			lr[i] = fmax(r->radius, 0);
		}
		else
		{
			/* its vertices' cap holds it, being less than a hemisphere */
			sc_vec3		g = {0, 0, 0};

			for (int e = 0; e < r->nv; e++)
				g = (sc_vec3) {g.x + r->v[e].x, g.y + r->v[e].y, g.z + r->v[e].z};
			lc[i] = vnormalize(g);
			lr[i] = 0;
			for (int e = 0; e < r->nv; e++)
				lr[i] = fmax(lr[i], sc_angle(lc[i], r->v[e]));
		}
		lr[i] += 4 * SC_BND_EPS;
		lcos[i] = cos(fmin(lr[i], M_PI));
		if (r->kind == SC_REGION_CONE)
		{
			bnd_curve  *q = &cv[ncv];
			sc_vec3		w = fabs(r->center.z) < 0.9 ? (sc_vec3) {0, 0, 1} : (sc_vec3) {1, 0, 0};

			/* no boundary: empty, a point, or the whole sky */
			if (r->radius <= 0 || r->radius >= M_PI)
				continue;
			q->c = r->center;
			q->e1 = vnormalize(sc_cross(w, q->c));
			q->e2 = sc_cross(q->c, q->e1);
			q->k = cos(r->radius);
			q->s = sin(r->radius);
			q->omk = 2 * sin(r->radius / 2) * sin(r->radius / 2);
			q->rho = r->radius;
			q->len = 2 * M_PI;
			q->great = 0;
			q->leaf = i;
			q->bc = r->center;
			q->br = r->radius;
			ncv++;
			continue;
		}
		for (int e = 0; e < r->nv; e++)
		{
			bnd_curve  *q = &cv[ncv++];
			sc_vec3		va = r->v[e],
						vb = r->v[(e + 1) % r->nv];

			q->c = r->n[e];
			q->e1 = va;
			q->e2 = sc_cross(q->c, va);
			q->k = 0;
			q->s = 1;
			q->omk = 1;
			q->rho = M_PI / 2;
			q->len = atan2(sc_dot(vb, q->e2), sc_dot(vb, q->e1));
			q->great = 1;
			q->ve = vb;
			q->leaf = i;
			q->bc = vnormalize((sc_vec3) {va.x + vb.x, va.y + vb.y, va.z + vb.z});
			q->br = q->len / 2;
		}
	}
	lfirst[L.n] = ncv;
	/* which pieces' caps meet: no other pair of curves can cross */
	lmeet = SC_MALLOC(L.n * L.n);
	for (int i = 0; i < L.n; i++)
		for (int j = i; j < L.n; j++)
			lmeet[i * L.n + j] = lmeet[j * L.n + i] =
				(char) (sc_angle(lc[i], lc[j]) <= lr[i] + lr[j]);

	ts = SC_MALLOC(sizeof(double) * tcap);
	lin = SC_MALLOC(L.n);
	twin = SC_MALLOC(L.n);
	near = SC_MALLOC(L.n);
	for (int i = 0; i < ncv; i++)
	{
		bnd_curve  *q = &cv[i];
		int			nt = 0;

		/* cut it where other pieces' boundaries cross it or their vertices lie on it */
		bnd_push(&ts, &nt, &tcap, 0);
		bnd_push(&ts, &nt, &tcap, q->len);
		for (int j = 0; j < ncv; j++)
		{
			sc_vec3		x[2];
			int			nx;

			if (cv[j].leaf == q->leaf || !lmeet[q->leaf * L.n + cv[j].leaf])
			{
				j = lfirst[cv[j].leaf + 1] - 1;		/* the rest of that piece */
				continue;
			}
			if (sc_angle(q->bc, cv[j].bc) > q->br + cv[j].br + 4 * SC_BND_EPS)
				continue;
			nx = bnd_same_circle(q, &cv[j]) ? 0 : bnd_cross(q, &cv[j], x);
			if (nx == 2 && sc_angle(x[0], x[1]) < 1e-3 && bnd_gap(q, &cv[j], x) < SC_BND_TOUCH)
				nx = 0;			/* touching: neither side changes */
			for (int s = 0; s < nx; s++)
			{
				double		t = bnd_param(q, x[s]),
							u = bnd_param(&cv[j], x[s]);

				if (t >= 0 && u >= 0)
					bnd_push(&ts, &nt, &tcap, t);
			}
			/* a vertex: an edge's start (its end is the next edge's start) */
			if (cv[j].great)
			{
				sc_vec3		v = cv[j].e1;
				double		off = q->great ? fabs(asin(fmin(1, fmax(-1, sc_dot(v, q->c)))))
					: fabs(sc_angle(v, q->c) - q->rho);

				if (off < 2 * SC_BND_EPS)
				{
					double		t = bnd_param(q, v);

					if (t >= 0)
						bnd_push(&ts, &nt, &tcap, t);
				}
			}
		}
		qsort(ts, nt, sizeof(double), dbl_cmp);

		for (int k = 0; k + 1 < nt; k++)
		{
			double		t0 = ts[k],
						t1 = ts[k + 1],
						sign;
			sc_vec3		mid,
						pa,
						pb;
			int			in,
						out,
						dup = 0,
						npc;

			if (t1 - t0 < 1e-15)
				continue;
			mid = bnd_point(q, (t0 + t1) / 2);

			/*
			 * The composite just inside this piece (left of the arc) and just
			 * outside it: every other piece as it is at the midpoint, except
			 * one whose boundary runs along this very arc, which is inside on
			 * the same side as this piece or the opposite one.  When several
			 * pieces share the arc, the first of them gives it.
			 */
			for (int j = 0; j < L.n; j++)
			{
				twin[j] = 0;
				near[j] = j != q->leaf && sc_dot(mid, lc[j]) >= lcos[j];
			}
			for (int j = 0; j < L.n && !dup; j++)
			{
				if (!near[j])
					continue;
				for (int f = lfirst[j]; f < lfirst[j + 1] && !twin[j]; f++)
				{
					int			sgn;

					if (sc_angle(mid, cv[f].bc) > cv[f].br + 4 * SC_BND_EPS ||
						(sgn = bnd_same_circle(q, &cv[f])) == 0 || bnd_param(&cv[f], mid) < 0)
						continue;
					twin[j] = (signed char) sgn;
					dup = j < q->leaf;
				}
			}
			if (dup)
				continue;
			for (int side = 0; side < 2; side++)
			{
				int			kk = 0;

				for (int j = 0; j < L.n; j++)
					lin[j] = (j == q->leaf) ? (side == 0)
						: twin[j] ? (twin[j] > 0) == (side == 0)
						: !near[j] ? 0
						: (side == 0 ? bnd_leaf_in(L.leaf[j], mid) : lin[j]);
				if (side == 0)
					in = bnd_eval(z, lin, &kk);
				else
					out = bnd_eval(z, lin, &kk);
			}
			if (in == out)
				continue;
			sign = in ? 1 : -1;

			/* the arc in pieces of at most a quarter turn */
			npc = (int) ceil((t1 - t0) / (M_PI / 2));
			pa = bnd_point(q, t0);
			for (int p = 1; p <= npc; p++)
			{
				double		dt = (t1 - t0) / npc,
							da;
				sc_vec3		ab;

				pb = (p == npc) ? bnd_point(q, t1) : bnd_point(q, t0 + p * dt);
				da = bnd_tri(P, pa, pb);
				if (!q->great)
					da += dt * q->omk - bnd_tri(q->c, pa, pb);
				a += sign * da;
				ab = sc_cross((sc_vec3) {pa.x - P.x, pa.y - P.y, pa.z - P.z},
							  (sc_vec3) {pb.x - pa.x, pb.y - pa.y, pb.z - pa.z});
				da = q->s * q->s * bnd_tms(dt);
				m.x += sign * 0.5 * (da * q->c.x + ab.x);
				m.y += sign * 0.5 * (da * q->c.y + ab.y);
				m.z += sign * 0.5 * (da * q->c.z + ab.z);
				pa = pb;
			}
		}
	}

	/*
	 * The region lies in its bounding cap, so its area cannot exceed the
	 * cap's; anything else means the cuts or the point tests went wrong (a
	 * degenerate input the tolerances do not cover), and the cells decide.
	 */
	if (a > -1e-12 && a <= 2 * M_PI * (1 - cos(R)) * (1 + 1e-9) + 1e-15)
	{
		*area = fmax(a, 0);
		*moment = m;
		ok = 1;
	}
done:
	if (near)
		SC_FREE(near);
	if (lmeet)
		SC_FREE(lmeet);
	if (lc)
		SC_FREE(lc);
	if (lr)
		SC_FREE(lr);
	if (lcos)
		SC_FREE(lcos);
	if (lfirst)
		SC_FREE(lfirst);
	if (lin)
		SC_FREE(lin);
	if (twin)
		SC_FREE(twin);
	if (ts)
		SC_FREE(ts);
	if (cv)
		SC_FREE(cv);
	if (L.leaf)
		SC_FREE(L.leaf);
	return ok;
}

/* what the set operations leave undecided: from the boundary, else over cells */
static void
overlap_measure(const sc_region *z, double *area, sc_vec3 *moment, double *err)
{
	if (boundary_measure(z, area, moment))
	{
		*err = 0;
		return;
	}
	sc_region_integrate(z, area, moment, err);
}

/*
 * Area and moment exactly.  The set operations decide what they can, and
 * what they leave is measured from its boundary (boundary_measure()) when it
 * is of cones and polygons within a hemisphere, else over cells:
 *
 * - a cone, polygon or MOC: its own area; its moment in closed form (a cone),
 *   from its edges (a polygon) or from its cells (a MOC);
 * - NOT: the sphere's (area 4 pi, moment 0) less its operand's;
 * - UNION: the pieces fall into groups that meet one another; a group of one
 *   piece is that piece, a piece inside another of its group is dropped, and
 *   a group still of several pieces is measured on its own, from its
 *   boundary or over cells;
 * - INTERSECTION: nothing if two operands miss each other, the operand inside
 *   all the others if there is one;
 * - DIFFERENCE: the first operand if the second misses it, nothing if the
 *   second holds it, their difference if the first holds the second;
 *
 * so only overlapping pieces with a MOC among them, or larger than a
 * hemisphere, are integrated.  *err is the integrated parts' bound, 0 when
 * nothing was integrated.  Whether pieces meet or hold one another is decided
 * as INTERSECTS and CONTAINS decide it: exactly between cones and polygons,
 * over cells to 1e-4 of the smallest piece between composites, which is why
 * a composite of composites is measured from its boundary first, where it
 * can be, and an overlap thinner than that is not subtracted only where it
 * cannot.
 */
static void region_measure(const sc_region *z, double *area, sc_vec3 *moment, double *err);

static void
prim_measure(const sc_region *r, double *area, sc_vec3 *moment)
{
	*area = r->area;
	if (r->kind == SC_REGION_CONE)
	{
		/* a cap's: pi sin^2(radius) along its axis */
		double		w = (r->radius < 0) ? 0 : M_PI * sin(r->radius) * sin(r->radius);

		*moment = (sc_vec3) {w * r->center.x, w * r->center.y, w * r->center.z};
	}
	else if (SC_REGION_IS_MOC(r))
	{
		moc_cap_acc acc = {{0, 0, 0}, {0, 0, 1}, 0, 0};
		double		w = M_PI / 3.0; /* an order-0 cell, in steradians */

		for (int i = 0; i < r->nmoc; i++)
			moc_range_cells(r->mlo[i], r->mhi[i], moc_cap_moment, &acc);
		*moment = (sc_vec3) {w * acc.sum.x, w * acc.sum.y, w * acc.sum.z};
	}
	else
		*moment = poly_moment(r);
}

/* add (sign = +1) or take away (-1) what region_measure gives for z */
static void
measure_add(const sc_region *z, int sign, double *area, sc_vec3 *moment, double *err)
{
	double		a,
				e;
	sc_vec3		m;

	region_measure(z, &a, &m, &e);
	*area += sign * a;
	moment->x += sign * m.x;
	moment->y += sign * m.y;
	moment->z += sign * m.z;
	*err += e;
}

static int
uf_root(int *parent, int i)
{
	while (parent[i] != i)
		i = parent[i] = parent[parent[i]];
	return i;
}

static void
union_measure(const sc_region *z, double *area, sc_vec3 *moment, double *err)
{
	int			n = z->nkids;
	int		   *parent = SC_MALLOC(sizeof(int) * n),
			   *gone = SC_MALLOC(sizeof(int) * n);
	sc_region  *sub = SC_MALLOC(sizeof(sc_region) * n);

	for (int i = 0; i < n; i++)
	{
		parent[i] = i;
		gone[i] = 0;
	}
	for (int i = 0; i < n; i++)
		for (int j = i + 1; j < n; j++)
			if (uf_root(parent, i) != uf_root(parent, j) &&
				region_meets(&z->kids[i], &z->kids[j]))
				parent[uf_root(parent, i)] = uf_root(parent, j);

	/* a piece inside another piece adds nothing (of two equal, keep the first) */
	for (int i = 0; i < n; i++)
		for (int j = 0; j < n && !gone[i]; j++)
			if (j != i && !gone[j] && uf_root(parent, i) == uf_root(parent, j) &&
				region_within(&z->kids[i], &z->kids[j]))
				gone[i] = 1;

	for (int g = 0; g < n; g++)
	{
		int			ns = 0;
		double		est = 0;

		if (uf_root(parent, g) != g)
			continue;
		for (int i = 0; i < n; i++)
			if (!gone[i] && uf_root(parent, i) == g)
			{
				sub[ns++] = z->kids[i];
				est += z->kids[i].area;
			}
		if (ns == 1)
			measure_add(&sub[0], 1, area, moment, err);
		else
		{
			sc_region	u = {0};
			double		a,
						e;
			sc_vec3		m;

			u.kind = SC_REGION_UNION;
			u.nkids = ns;
			u.kids = sub;
			u.area = est;		/* an upper bound, as the cost model's */
			overlap_measure(&u, &a, &m, &e);
			*area += a;
			moment->x += m.x;
			moment->y += m.y;
			moment->z += m.z;
			*err += e;
		}
	}
	SC_FREE(sub);
	SC_FREE(gone);
	SC_FREE(parent);
}

static void
region_measure(const sc_region *z, double *area, sc_vec3 *moment, double *err)
{
	*area = 0;
	*moment = (sc_vec3) {0, 0, 0};
	*err = 0;
	if (!SC_REGION_IS_COMPOSITE(z))
	{
		prim_measure(z, area, moment);
		return;
	}
	/*
	 * Operands that are cones and polygons are decided exactly below (their
	 * INTERSECTS and CONTAINS are geometric), and faster than the boundary
	 * when they miss or hold one another.  Composite operands would be
	 * decided over cells, to 1e-4 of the smallest piece: their boundary
	 * first.
	 */
	if (z->kind != SC_REGION_NOT)
	{
		int			plain = 1;

		for (int i = 0; i < z->nkids && plain; i++)
			plain = !SC_REGION_IS_COMPOSITE(&z->kids[i]) && !SC_REGION_IS_MOC(&z->kids[i]);
		if (!plain && boundary_measure(z, area, moment))
			return;
	}
	switch (z->kind)
	{
		case SC_REGION_NOT:
			*area = 4 * M_PI;
			measure_add(&z->kids[0], -1, area, moment, err);
			return;
		case SC_REGION_UNION:
			union_measure(z, area, moment, err);
			return;
		case SC_REGION_INTERSECTION:
			for (int i = 0; i < z->nkids; i++)
				for (int j = i + 1; j < z->nkids; j++)
					if (!region_meets(&z->kids[i], &z->kids[j]))
						return;
			for (int i = 0; i < z->nkids; i++)
			{
				int			inside = 1;

				for (int j = 0; j < z->nkids && inside; j++)
					if (j != i && !region_within(&z->kids[i], &z->kids[j]))
						inside = 0;
				if (inside)
				{
					measure_add(&z->kids[i], 1, area, moment, err);
					return;
				}
			}
			break;
		case SC_REGION_DIFFERENCE:
			if (!region_meets(&z->kids[0], &z->kids[1]))
			{
				measure_add(&z->kids[0], 1, area, moment, err);
				return;
			}
			if (region_within(&z->kids[0], &z->kids[1]))
				return;
			if (region_within(&z->kids[1], &z->kids[0]))
			{
				measure_add(&z->kids[0], 1, area, moment, err);
				measure_add(&z->kids[1], -1, area, moment, err);
				return;
			}
			break;
		default:
			break;
	}
	overlap_measure(z, area, moment, err);
}

void
sc_region_measure(const sc_region *r, double *area, sc_vec3 *moment, double *err)
{
	region_measure(r, area, moment, err);
	if (*area < 0)
		*area = 0;				/* a difference of exact areas, rounded below 0 */
}

/* ------------------------------------------------------------------ */
/* density model                                                      */
/* ------------------------------------------------------------------ */

/* fraction of rows with cell < x, piecewise linear over histogram buckets */
static double
hist_cdf(const sc_density *d, int64_t x)
{
	const int64_t *b = d->bounds;
	int			nb = d->nbounds - 1;
	int			lo = 0,
				hi = nb - 1;
	double		w,
				frac;

	if (x <= b[0])
		return 0.0;
	if (x > b[nb])
		return 1.0;
	while (lo < hi)
	{
		int			mid = (lo + hi + 1) / 2;

		if (b[mid] < x)
			lo = mid;
		else
			hi = mid - 1;
	}
	w = (double) (b[lo + 1] - b[lo]);
	frac = (w > 0) ? (double) (x - b[lo]) / w : 1.0;
	return (lo + fmin(frac, 1.0)) / nb;
}

double
sc_density_rows(const sc_density *d, int64_t lo, int64_t hi)
{
	if (hi < lo)
		return 0.0;

	/*
	 * The count map, when there is one.  Binary search for the first cell that
	 * can overlap, then sum: whole cells contribute their count, the two ends
	 * contribute the fraction of their cell that the interval covers.  Inside
	 * one map cell this is still an assumption of uniformity, but the map is
	 * built so that a cell holds few enough rows for that to be harmless.
	 */
	if (d != NULL && d->nmap > 0)
	{
		int			a = 0,
					b = d->nmap - 1,
					i;
		double		rows = 0;

		while (a < b)					/* first cell with map_hi >= lo */
		{
			int			m = (a + b) / 2;

			if (d->map_hi[m] < lo)
				a = m + 1;
			else
				b = m;
		}
		for (i = a; i < d->nmap && d->map_lo[i] <= hi; i++)
		{
			int64_t		s = (d->map_lo[i] > lo) ? d->map_lo[i] : lo;
			int64_t		e = (d->map_hi[i] < hi) ? d->map_hi[i] : hi;
			double		span = (double) (d->map_hi[i] - d->map_lo[i]) + 1.0;

			if (e < s)
				continue;
			rows += d->map_n[i] * (((double) (e - s) + 1.0) / span);
		}
		return rows;
	}

	if (d == NULL || d->nbounds < 2)
	{
		double		n = (d && d->ntotal > 0) ? d->ntotal : 1e6;

		return n * ((double) (hi - lo) + 1.0) / (double) SC_NPIX29;
	}
	return d->ntotal * (hist_cdf(d, hi + 1) - hist_cdf(d, lo));
}

/* ------------------------------------------------------------------ */
/* covering                                                           */
/* ------------------------------------------------------------------ */

/*
 * Fast seed for small cones.  Descending from the 12 base pixels costs
 * ~10 classifications per order, which dominates per-probe cost in
 * cross-matches.  Instead, bound the disc by an interval in (tt, z), where
 * tt = phi * 2/pi, and push that interval through the same piecewise formulas
 * loc2pix() uses (equatorial zone: jp/jm linear in (tt, z); polar caps:
 * jp/jm = tmp * (tp, 1-tp)).  Every point of the disc lies in the interval,
 * so every pixel it can touch is enumerated -- no neighbour tables and no
 * sampling.  Candidates are then classified like any other cell.
 */
#define SEED_MAX 192

typedef struct
{
	int			n;
	int64_t		pix[SEED_MAX];
} seed_t;

static int
seed_add(seed_t *s, int64_t pix)
{
	for (int i = 0; i < s->n; i++)
		if (s->pix[i] == pix)
			return 1;
	if (s->n >= SEED_MAX)
		return 0;
	s->pix[s->n++] = pix;
	return 1;
}

/* equatorial formula, 0 <= ta <= tb < 4, -2/3 <= za <= zb <= 2/3 */
static int
seed_equatorial(int order, double ta, double tb, double za, double zb, seed_t *s)
{
	int64_t		n = (int64_t) 1 << order;
	const double e = 1e-6;			/* pixels */
	int64_t		jp_lo = (int64_t) floor(n * (0.5 + ta - 0.75 * zb) - e),
				jp_hi = (int64_t) floor(n * (0.5 + tb - 0.75 * za) + e),
				jm_lo = (int64_t) floor(n * (0.5 + ta + 0.75 * za) - e),
				jm_hi = (int64_t) floor(n * (0.5 + tb + 0.75 * zb) + e);

	if (jp_lo < 0)
		jp_lo = 0;
	if (jm_lo < 0)
		jm_lo = 0;
	if ((jp_hi - jp_lo + 1) * (jm_hi - jm_lo + 1) > SEED_MAX)
		return 0;
	for (int64_t jp = jp_lo; jp <= jp_hi; jp++)
		for (int64_t jm = jm_lo; jm <= jm_hi; jm++)
		{
			int64_t		ifp = jp >> order,
						ifm = jm >> order;
			int			face;

			if (ifp > 4 || ifm > 4)
				continue;
			if (ifp == ifm)
				face = (int) (ifp | 4);
			else if (ifp < ifm)
				face = (int) ifp;
			else
				face = (int) (ifm + 8);
			if (!seed_add(s, sc_xyf2nest(order, jm & (n - 1), n - (jp & (n - 1)) - 1, face)))
				return 0;
		}
	return 1;
}

/* polar formula for quadrant q, q <= ta <= tb <= q+1, |dec| in [dnear, dfar] (rad) */
static int
seed_polar(int order, int north, int q, double ta, double tb,
		   double dnear, double dfar, seed_t *s)
{
	int64_t		n = (int64_t) 1 << order;
	const double e = 1e-6;
	/* tmp = n * sqrt(3 (1 - |z|)) written with cos() for precision at the pole */
	double		tmp_lo = n * cos(dfar) / sqrt((1.0 + sin(dfar)) / 3.0) * (1 - 1e-12);
	double		tmp_hi = n * cos(dnear) / sqrt((1.0 + sin(dnear)) / 3.0) * (1 + 1e-12);
	double		tp_lo = fmax(0.0, ta - q),
				tp_hi = fmin(1.0, tb - q);
	int64_t		jp_lo = (int64_t) floor(tp_lo * tmp_lo - e),
				jp_hi = (int64_t) floor(tp_hi * tmp_hi + e),
				jm_lo = (int64_t) floor((1.0 - tp_hi) * tmp_lo - e),
				jm_hi = (int64_t) floor((1.0 - tp_lo) * tmp_hi + e);

	if (jp_lo < 0)
		jp_lo = 0;
	if (jm_lo < 0)
		jm_lo = 0;
	if (jp_hi > n - 1)
		jp_hi = n - 1;
	if (jm_hi > n - 1)
		jm_hi = n - 1;
	if (jp_lo > jp_hi)
		jp_lo = jp_hi;
	if (jm_lo > jm_hi)
		jm_lo = jm_hi;
	if ((jp_hi - jp_lo + 1) * (jm_hi - jm_lo + 1) > SEED_MAX)
		return 0;
	for (int64_t jp = jp_lo; jp <= jp_hi; jp++)
		for (int64_t jm = jm_lo; jm <= jm_hi; jm++)
		{
			int64_t		pix = north ? sc_xyf2nest(order, n - jm - 1, n - jp - 1, q)
				: sc_xyf2nest(order, jp, jm, q + 8);

			if (!seed_add(s, pix))
				return 0;
		}
	return 1;
}

/* enumerate candidate pixels at `order` for a cone; 0 if more than SEED_MAX */
static int
seed_cone_at(const sc_region *r, int order, seed_t *s)
{
	const double z23 = 2.0 / 3.0;
	const double d23 = asin(2.0 / 3.0);
	double		dec_c = asin(fmax(-1.0, fmin(1.0, r->center.z)));
	double		rad = r->radius * (1 + 1e-12) + 1e-15;
	double		dlo = fmax(-M_PI / 2, dec_c - rad),
				dhi = fmin(M_PI / 2, dec_c + rad);
	double		tints[2][2];
	int			nint = 0;

	s->n = 0;

	/* tt interval(s), normalised into [0, 4) */
	if (fabs(dec_c) + rad >= M_PI / 2 - 1e-12)
	{
		tints[0][0] = 0.0;
		tints[0][1] = 4.0;
		nint = 1;
	}
	else
	{
		double		tc = atan2(r->center.y, r->center.x) * (2.0 / M_PI);
		double		dt = asin(fmin(1.0, sin(rad) / cos(dec_c))) * (2.0 / M_PI) * (1 + 1e-12) + 1e-15;
		double		a,
					b;

		if (tc < 0)
			tc += 4.0;
		a = tc - dt;
		b = tc + dt;
		if (b - a >= 4.0)
		{
			tints[0][0] = 0.0;
			tints[0][1] = 4.0;
			nint = 1;
		}
		else if (a < 0)
		{
			tints[0][0] = 0.0;
			tints[0][1] = b;
			tints[1][0] = a + 4.0;
			tints[1][1] = 4.0;
			nint = 2;
		}
		else if (b >= 4.0)
		{
			tints[0][0] = a;
			tints[0][1] = 4.0;
			tints[1][0] = 0.0;
			tints[1][1] = b - 4.0;
			nint = 2;
		}
		else
		{
			tints[0][0] = a;
			tints[0][1] = b;
			nint = 1;
		}
	}

	for (int t = 0; t < nint; t++)
	{
		double		ta = tints[t][0],
					tb = fmin(tints[t][1], 4.0 - 1e-15);

		/* equatorial zone */
		{
			double		za = fmax(sin(dlo), -z23),
						zb = fmin(sin(dhi), z23);

			if (za <= zb && !seed_equatorial(order, ta, tb, za, zb, s))
				return 0;
		}
		/* polar caps */
		for (int north = 0; north <= 1; north++)
		{
			double		dnear = north ? fmax(dlo, d23) : fmax(-dhi, d23);
			double		dfar = north ? dhi : -dlo;

			if (dfar < d23)
				continue;
			dnear = fmax(d23 - 1e-12, dnear - 1e-12);
			dfar = fmin(M_PI / 2, dfar + 1e-12);
			for (int q = (int) floor(ta); q <= 3 && q <= (int) floor(tb); q++)
				if (!seed_polar(order, north, q, fmax(ta, (double) q), fmin(tb, q + 1.0),
								dnear, dfar, s))
					return 0;
		}
	}
	return 1;
}

static int
seed_cone(const sc_region *r, seed_t *s)
{
	int			order;

	if (r->kind != SC_REGION_CONE || r->radius < 0 || r->radius > 10.0 * M_PI / 180)
		return -1;
	order = (r->radius > 0) ? (int) floor(log2(1.0 / (2.0 * r->radius))) : SC_MAX_ORDER;
	if (order > SC_MAX_ORDER)
		order = SC_MAX_ORDER;
	for (; order >= 0; order--)
		if (seed_cone_at(r, order, s))
			return order;
	return -1;
}

/*
 * Whether a cone can hold an order-29 cell in [kmin, kmax]: 0 when none of
 * the pixels its seed enumerates -- every pixel the disc can touch, at the
 * order seed_cone() picks, about twice its radius -- overlaps the interval.
 * Rigorous, as the seed is, and a few dozen operations: a cross-match tests
 * it before covering a cone against an index whose keys (a partition's
 * cells) cannot hold it.  1 when it may, or when the cone is too large to
 * seed.
 */
/*
 * The lowest and highest order-29 cell a cone can hold, from its seed (the
 * pixels the disc can touch): an interval that every cell of the cone lies
 * in, for partition pruning.  The whole sky when the cone is too large to
 * seed; lo > hi when it holds nothing (a negative radius).
 */
void
sc_cone_key_bounds(const sc_region *r, int64_t *lo, int64_t *hi)
{
	seed_t		s;
	int			order;

	*lo = 0;
	*hi = 12 * ((int64_t) 1 << (2 * SC_MAX_ORDER)) - 1;
	if (r->kind == SC_REGION_CONE && r->radius < 0)
	{
		*lo = 1;
		*hi = 0;
		return;
	}
	order = seed_cone(r, &s);

	/*
	 * A cone past seed_cone()'s 10 deg, but within 90 deg, where the seed's
	 * interval in (tt, z) still holds every point of the disc: seeded at a
	 * coarse order instead, cells of 7 deg and up, which bounds its cells as
	 * well, if more loosely.
	 */
	if (order < 0 && r->kind == SC_REGION_CONE && r->radius < M_PI / 2)
	{
		for (order = 3; order >= 0; order--)
			if (seed_cone_at(r, order, &s))
				break;
	}
	if (order < 0 || s.n == 0)
		return;
	*lo = sc_pix_lo(order, s.pix[0]);
	*hi = sc_pix_hi(order, s.pix[0]);
	for (int i = 1; i < s.n; i++)
	{
		if (sc_pix_lo(order, s.pix[i]) < *lo)
			*lo = sc_pix_lo(order, s.pix[i]);
		if (sc_pix_hi(order, s.pix[i]) > *hi)
			*hi = sc_pix_hi(order, s.pix[i]);
	}
}

int
sc_cone_may_meet_keys(const sc_region *r, int64_t kmin, int64_t kmax)
{
	seed_t		s;
	int			order = seed_cone(r, &s);

	if (order < 0)
		return 1;
	for (int i = 0; i < s.n; i++)
		if (sc_pix_hi(order, s.pix[i]) >= kmin && sc_pix_lo(order, s.pix[i]) <= kmax)
			return 1;
	return 0;
}

typedef struct
{
	int64_t		pix;
	int			order;
	double		pot;			/* expected false-positive rows (priority) */
} cand_t;

typedef struct
{
	cand_t	   *a;
	int			n,
				cap;
} heap_t;

static void
heap_push(heap_t *h, cand_t c)
{
	int			i;

	if (h->n == h->cap)
	{
		h->cap = h->cap ? 2 * h->cap : 64;
		h->a = h->a ? SC_REALLOC(h->a, sizeof(cand_t) * h->cap)
			: SC_MALLOC(sizeof(cand_t) * h->cap);
	}
	i = h->n++;
	while (i > 0 && h->a[(i - 1) / 2].pot < c.pot)
	{
		h->a[i] = h->a[(i - 1) / 2];
		i = (i - 1) / 2;
	}
	h->a[i] = c;
}

static cand_t
heap_pop(heap_t *h)
{
	cand_t		top = h->a[0],
				last = h->a[--h->n];
	int			i = 0;

	for (;;)
	{
		int			l = 2 * i + 1,
					m;

		if (l >= h->n)
			break;
		m = (l + 1 < h->n && h->a[l + 1].pot > h->a[l].pot) ? l + 1 : l;
		if (h->a[m].pot <= last.pot)
			break;
		h->a[i] = h->a[m];
		i = m;
	}
	if (h->n > 0)
		h->a[i] = last;
	return top;
}

typedef struct
{
	sc_range   *a;
	int			n,
				cap;
} rlist_t;

static void
rlist_add(rlist_t *l, int64_t lo, int64_t hi)
{
	if (l->n == l->cap)
	{
		l->cap = l->cap ? 2 * l->cap : 64;
		l->a = l->a ? SC_REALLOC(l->a, sizeof(sc_range) * l->cap)
			: SC_MALLOC(sizeof(sc_range) * l->cap);
	}
	l->a[l->n].lo = lo;
	l->a[l->n].hi = hi;
	l->n++;
}

static int
range_cmp(const void *a, const void *b)
{
	int64_t		x = ((const sc_range *) a)->lo,
				y = ((const sc_range *) b)->lo;

	return (x > y) - (x < y);
}

static int
double_idx_cmp_ctx_values(const void *a, const void *b, const double *vals)
{
	double		x = vals[*(const int *) a],
				y = vals[*(const int *) b];

	return (x > y) - (x < y);
}

/* qsort has no context argument in C99; keep the gap costs in a static */
static const double *gap_sort_vals;
static int
gap_idx_cmp(const void *a, const void *b)
{
	return double_idx_cmp_ctx_values(a, b, gap_sort_vals);
}

void
sc_cover_params_default(sc_cover_params *p)
{
	p->max_order = SC_MAX_ORDER;
	p->max_ranges = 64;
	p->range_cost = 30.0;
	p->split_cost = 1.0;
	p->probe_split_cost = 1.0;
	p->max_steps = 4000;
	p->max_area_ratio = 64.0;
	p->use_seed = 1;
	p->direct = 1;
	p->force_order = -1;
}

static inline double
order_area(int order)
{
	return 4.0 * M_PI / (double) ((int64_t) 12 << (2 * order));
}

static double
potential(const sc_region *r, double e, double f_out, int order)
{
	double		a_cell = order_area(order);
	double		f_small = 1.0 - fmin(1.0, r->area / a_cell);

	return e * fmax(f_out, f_small);
}

/*
 * The cell order to cover a cone with.
 *
 * Cost(s) = ranges(s) * range_cost + rho * (area covered - area of the cone),
 * with cells of size s covering a disc of radius r:
 *
 *     area covered ~ pi (r + beta s)^2       (cells stick out by ~beta s)
 *     ranges       ~ gamma r / s, at least one
 *
 * For s << r that minimises at s = sqrt(gamma range_cost / (2 pi beta rho)) --
 * independent of the radius: the sky's local density and the price of a range
 * decide how finely it is worth cutting.  For s >~ r the covering is a handful
 * of cells and the balance is different, so rather than solve the branches the
 * cost is evaluated at all 30 orders (a few flops each) and the cheapest taken,
 * which also lets max_ranges and the area guard simply drop candidates.
 *
 * rho comes from the density map around the cone's own centre, so a crowded
 * field is cut finer than empty sky with no refinement loop at all.
 */
#define SC_ORDER0_SIZE 1.0233267079464885		/* sqrt(4 pi / 12), radians */
#define SC_COVER_BETA 0.7
#define SC_COVER_GAMMA 2.0

/* orders past the closed-form choice to score on the covering they produce */
int			sc_order_probe = 0;

/* rows a covering must hold, per cell examined, before probing one order finer */
#define SC_PROBE_MIN 8.0

static inline double
max_d(double a, double b)
{
	return a > b ? a : b;
}

static inline double
min_d(double a, double b)
{
	return a < b ? a : b;
}

static int
choose_order(const sc_region *r, const sc_density *d, const sc_cover_params *p,
			 double *rho_out)
{
	int			m,
				best = p->max_order;
	int64_t		pix;
	double		rows,
				rho,
				s,
				sk,
				s_max = INFINITY,
				best_cost = INFINITY;

	/* forced, and the density not asked for: nothing to compute */
	if (p->force_order >= 0 && rho_out == NULL)
		return Min(p->force_order, p->max_order);

	/* local density: rows per steradian in a cell a few times the cone */
	s = fmax(4.0 * fmax(r->radius, 1e-12), 1e-6);
	m = (int) floor(log2(SC_ORDER0_SIZE / s));
	m = Max(0, Min(m, SC_MAX_ORDER));
	pix = r->center_pix >> (2 * (SC_MAX_ORDER - m));
	rows = sc_density_rows(d, sc_pix_lo(m, pix), sc_pix_hi(m, pix));
	rho = rows / order_area(m);
	if (!(rho > 0))
		rho = (d && d->ntotal > 0 ? d->ntotal : 1e6) / (4.0 * M_PI);
	if (rho_out)
		*rho_out = rho;

	if (p->force_order >= 0)
		return Min(p->force_order, p->max_order);

	if (p->max_area_ratio > 0)
		s_max = sqrt(p->max_area_ratio * fmax(r->area, order_area(SC_MAX_ORDER)));

	/*
	 * Every quantity here is finite and non-negative, so max_d()/min_d() give
	 * what fmax()/fmin() would, without the library call (which the loop
	 * otherwise makes ninety times); and halving is exact, so sk is the same
	 * SC_ORDER0_SIZE / 2^k it was when divided out for each k.
	 */
	sk = SC_ORDER0_SIZE * 2.0;
	for (int k = 0; k <= p->max_order; k++)
	{
		double		reach,
					covered,
					ncells,
					nranges,
					cost;

		sk *= 0.5;
		if (sk > s_max)
			continue;
		reach = r->radius + SC_COVER_BETA * sk;
		covered = M_PI * reach * reach;
		ncells = max_d(1.0, covered / (sk * sk));
		nranges = max_d(1.0, min_d(ncells, SC_COVER_GAMMA * r->radius / sk + 1.0));
		if (nranges > (double) p->max_ranges)
			continue;
		cost = nranges * p->range_cost + rho * max_d(0.0, covered - r->area);
		if (cost < best_cost)
		{
			best_cost = cost;
			best = k;
		}
	}
	return Max(0, Min(best, p->max_order));
}

/*
 * A covering at the order choose_order() asks for.
 *
 * The cells are enumerated exactly, by pushing the cone's (tt, z) interval
 * through the HEALPix formulas.  That box is loose at high declination, where
 * a small cone spans a wide range of longitude, so the enumeration may only
 * fit at a coarser order than wanted; from there the cells are split down to
 * the target, which costs one cheap cap test per child and keeps the work
 * proportional to the cone's boundary.  Only the last level is classified
 * with the exact cell geometry, which is where dropping a cell actually
 * removes rows.
 */
static int
cover_cone_direct(const sc_region *r, const sc_density *d,
				  const sc_cover_params *p, rlist_t *kept, int *steps,
				  double *rho_out)
{
	seed_t		sd;
	int			target = choose_order(r, d, p, rho_out);
	int			budget = 4 * Max(p->max_ranges, 4) + 16;
	int			k,
				ncur = 0,
				cap = 256;
	int64_t    *cur,
			   *next;

	/*
	 * Each kept cell's centre and cap class, from the test that kept it: the
	 * last level is tested again, with the exact geometry, from the same
	 * centre, and a cell the cap already called IN needs no second test (IN
	 * cannot be OUT, whichever test answers).
	 */
	sc_vec3    *curv,
			   *nextv;
	sc_class   *curc,
			   *nextc;

	for (k = target; k >= 0; k--)
		if (seed_cone_at(r, k, &sd))
			break;
	if (k < 0)
		return -1;				/* too many cells: fall back to the descent */

	cap = Max(budget, sd.n) * 4 + 16;
	/* one block for the six arrays, the widest elements first */
	curv = SC_MALLOC((2 * sizeof(sc_vec3) + 2 * sizeof(int64_t) + 2 * sizeof(sc_class)) * cap);
	nextv = curv + cap;
	cur = (int64_t *) (nextv + cap);
	next = cur + cap;
	curc = (sc_class *) (next + cap);
	nextc = curc + cap;
	for (int i = 0; i < sd.n; i++)
	{
		double		fo;
		sc_vec3		c = sc_pix2vec(k, sd.pix[i]);
		sc_class	cls;

		(*steps)++;
		cls = classify_cap_cone_at(r, k, c, &fo);
		if (cls != SC_OUT)
		{
			curv[ncur] = c;
			curc[ncur] = cls;
			cur[ncur++] = sd.pix[i];
		}
	}

	while (k < target && ncur > 0)
	{
		int			nnext = 0;
		int			ok = 1;

		for (int i = 0; i < ncur && ok; i++)
			for (int c = 0; c < 4; c++)
			{
				int64_t		child = 4 * cur[i] + c;
				double		fo;
				sc_vec3		v = sc_pix2vec(k + 1, child);
				sc_class	cls;

				(*steps)++;
				cls = classify_cap_cone_at(r, k + 1, v, &fo);
				if (cls == SC_OUT)
					continue;
				if (nnext >= cap || nnext >= budget)
				{
					ok = 0;		/* this level is as fine as the budget allows */
					break;
				}
				nextv[nnext] = v;
				nextc[nnext] = cls;
				next[nnext++] = child;
			}
		if (!ok)
			break;
		memcpy(cur, next, sizeof(int64_t) * nnext);
		memcpy(curv, nextv, sizeof(sc_vec3) * nnext);
		memcpy(curc, nextc, sizeof(sc_class) * nnext);
		ncur = nnext;
		k++;
	}

	for (int i = 0; i < ncur; i++)
	{
		(*steps)++;
		if (curc[i] != SC_IN && cell_is_out_at(r, k, cur[i], curv[i]))
			continue;
		rlist_add(kept, sc_pix_lo(k, cur[i]), sc_pix_hi(k, cur[i]));
	}
	SC_FREE(curv);
	return k;
}


/*
 * Merge gaps that are cheaper to scan than to skip, then the cheapest
 * remaining gaps until the range count fits max_ranges.  Applied to every
 * candidate covering before it is scored, not only to the winner: a fine
 * covering has many separate runs before its gaps are merged, and scoring it
 * on that count charges for ranges the final plan would never contain --
 * which is what kept the probe from ever choosing one.
 */
static void
merge_gaps(rlist_t *l, const sc_density *d, const sc_cover_params *p, double area_cap)
{
	if (l->n > 1)
	{
		int			ng = l->n - 1;
		double	   *gc = SC_MALLOC(sizeof(double) * ng);
		char	   *merge = SC_MALLOC(ng);
		int		   *idx = SC_MALLOC(sizeof(int) * ng);
		int			remaining = l->n,
					nidx = 0,
					m = 0;

		for (int i = 0; i < ng; i++)
		{
			int64_t		glo = l->a[i].hi + 1,
						ghi = l->a[i + 1].lo - 1;

			gc[i] = sc_density_rows(d, glo, ghi);
			merge[i] = gc[i] <= p->range_cost &&
				((double) (ghi - glo) + 1.0) * SC_PIX29_AREA <= area_cap;
			if (merge[i])
				remaining--;
			else
				idx[nidx++] = i;
		}
		if (remaining > p->max_ranges)
		{
			gap_sort_vals = gc;
			qsort(idx, nidx, sizeof(int), gap_idx_cmp);
			for (int j = 0; j < nidx && remaining > p->max_ranges; j++)
			{
				merge[idx[j]] = 1;
				remaining--;
			}
		}
		for (int i = 0; i < ng; i++)
		{
			if (merge[i])
				l->a[m].hi = l->a[i + 1].hi;
			else
				l->a[++m] = l->a[i + 1];
		}
		l->n = m + 1;
		SC_FREE(gc);
		SC_FREE(merge);
		SC_FREE(idx);
	}
}

/*
 * Sort, merge adjacent, and score a candidate covering.
 *
 * score = ranges * range_cost + expected rows inside the covering
 *       + cells examined * step_cost
 *
 * all three in rows.  The region's own rows are the same for every candidate,
 * so they cancel and are not subtracted.  step_cost is passed in rather than
 * read from p->split_cost because the only caller is the order-probe loop,
 * which charges its own probe_split_cost for cells examined -- a different
 * cost than the descent's split/keep decision charges for the same unit.
 */
static double
rlist_score(rlist_t *l, const sc_density *d, const sc_cover_params *p, int steps,
			double step_cost, double region_area, double *rows_out)
{
	double		rows = 0;
	int			m = 0;

	if (l->n <= 0)
		return INFINITY;
	qsort(l->a, l->n, sizeof(sc_range), range_cmp);
	for (int i = 1; i < l->n; i++)
	{
		if (l->a[i].lo <= l->a[m].hi + 1)
		{
			if (l->a[i].hi > l->a[m].hi)
				l->a[m].hi = l->a[i].hi;
		}
		else
			l->a[++m] = l->a[i];
	}
	l->n = m + 1;
	merge_gaps(l, d, p, (p->max_area_ratio > 0)
			   ? p->max_area_ratio * fmax(region_area, order_area(SC_MAX_ORDER)) : INFINITY);
	for (int i = 0; i < l->n; i++)
		rows += sc_density_rows(d, l->a[i].lo, l->a[i].hi);
	if (rows_out)
		*rows_out = rows;
	return l->n * p->range_cost + rows + steps * step_cost;
}

/*
 * The covering of a composite from its operands' own coverings, where that is
 * sound: the union of the operands' coverings covers their union, the
 * intersection of any of them covers the intersection, and the first
 * operand's covers a difference (used while the part taken away is at most
 * half of it).  A circle operand then takes the direct cone
 * path instead of being classified cell by cell through the composite, which
 * the descent below would do (64% of a two-circle union's planning, under
 * callgrind).  NOT has no such covering -- the complement of a covering is
 * not one -- so a NOT, and an intersection whose every operand is a NOT,
 * are left to the descent: returns false for those, with nothing added.
 */
static bool
cover_composite(const sc_region *r, const sc_density *d, const sc_cover_params *p,
				rlist_t *out, int *steps)
{
	switch (r->kind)
	{
		case SC_REGION_UNION:
			for (int i = 0; i < r->nkids; i++)
			{
				sc_cover	kc;

				sc_cover_compute(&r->kids[i], d, p, &kc);
				*steps += kc.steps;
				for (int j = 0; j < kc.n; j++)
					rlist_add(out, kc.r[j].lo, kc.r[j].hi);
				sc_cover_free(&kc);
			}
			return true;

		case SC_REGION_DIFFERENCE:
			{
				sc_cover	kc;

				/*
				 * The first operand's covering keeps the hole.  Worth it while
				 * the hole is small; a thin ring would read many times its own
				 * rows, where the descent drops the cells inside the hole.
				 */
				if (r->kids[1].area > 0.5 * r->kids[0].area)
					return false;

				sc_cover_compute(&r->kids[0], d, p, &kc);
				*steps += kc.steps;
				for (int j = 0; j < kc.n; j++)
					rlist_add(out, kc.r[j].lo, kc.r[j].hi);
				sc_cover_free(&kc);
				return true;
			}

		case SC_REGION_INTERSECTION:
			{
				rlist_t		acc = {0};
				bool		first = true;

				for (int i = 0; i < r->nkids; i++)
				{
					sc_cover	kc;
					rlist_t		nx = {0};
					int			a = 0,
								b = 0;

					if (r->kids[i].kind == SC_REGION_NOT)
						continue;	/* most of the sky: it narrows nothing */
					sc_cover_compute(&r->kids[i], d, p, &kc);
					*steps += kc.steps;
					if (first)
					{
						for (int j = 0; j < kc.n; j++)
							rlist_add(&acc, kc.r[j].lo, kc.r[j].hi);
						first = false;
						sc_cover_free(&kc);
						continue;
					}
					/* both sorted, disjoint: intersect them */
					while (a < acc.n && b < kc.n)
					{
						int64_t		lo = Max(acc.a[a].lo, kc.r[b].lo),
									hi = Min(acc.a[a].hi, kc.r[b].hi);

						if (lo <= hi)
							rlist_add(&nx, lo, hi);
						if (acc.a[a].hi < kc.r[b].hi)
							a++;
						else
							b++;
					}
					sc_cover_free(&kc);
					if (acc.a)
						SC_FREE(acc.a);
					acc = nx;
					if (acc.n == 0)
						break;	/* empty: nothing to intersect further */
				}
				if (first)
					return false;
				for (int j = 0; j < acc.n; j++)
					rlist_add(out, acc.a[j].lo, acc.a[j].hi);
				if (acc.a)
					SC_FREE(acc.a);
				return true;
			}

		default:
			return false;
	}
}

/*
 * Rows the region itself is expected to hold, from its covering: the
 * covering's rows scaled by the share of its area the region fills, which
 * assumes the density even across the covering.  A MOC's are read from the
 * density over its own ranges instead: its covering merges the gaps between
 * them, and a coverage map's cells sit where the density is not even.
 */
double
sc_region_expected_rows(const sc_region *r, const sc_density *d, const sc_cover *cov)
{
	if (SC_REGION_IS_MOC(r))
	{
		double		n = 0;

		for (int i = 0; i < r->nmoc; i++)
			n += sc_density_rows(d, r->mlo[i], r->mhi[i]);
		return fmin(n, cov->exp_rows);
	}
	return cov->area > 0 ? cov->exp_rows * fmin(1.0, r->area / cov->area) : 0.0;
}

void
sc_cover_compute(const sc_region *r, const sc_density *d,
				 const sc_cover_params *p, sc_cover *out)
{

	heap_t		h = {0};
	rlist_t		kept = {0};
	int			nr = 0;			/* approximate number of ranges */
	int			steps = 0;
	int			deepest = 0;
	int			order = -1;
	double		rho = 0;
	double		area_cap = (p->max_area_ratio > 0)
		? p->max_area_ratio * fmax(r->area, order_area(SC_MAX_ORDER)) : INFINITY;

	memset(out, 0, sizeof(*out));

	if (SC_REGION_IS_COMPOSITE(r) && p->force_order < 0 &&
		cover_composite(r, d, p, &kept, &steps))
		goto finish;

	/* a MOC is its own covering; finish below merges what is cheap to merge */
	if (SC_REGION_IS_MOC(r) && p->force_order < 0)
	{
		for (int i = 0; i < r->nmoc; i++)
			rlist_add(&kept, r->mlo[i], r->mhi[i]);
		goto finish;
	}

	if (p->direct && r->kind == SC_REGION_CONE && r->radius >= 0 &&
		r->radius <= 10.0 * M_PI / 180)
	{
		/*
		 * The closed form of choose_order() estimates the number of index
		 * ranges as gamma * r / s -- ranges multiplying as the cells shrink.
		 * They do not: once adjacent cells are merged into ranges the count is
		 * nearly independent of the cell size (measured: 2.5 ranges for a 6'
		 * cone whether the cells are 0.4 degrees or 0.05, where the formula
		 * predicts twenty).  Charging for ranges that never appear stops the
		 * covering several orders too coarse and carries the false positives
		 * that go with it.
		 *
		 * So the closed form is used as a starting point and the orders from
		 * there are scored on the covering they actually produce, stopping at
		 * the first one that is worse.  Each probe costs an enumeration, which
		 * is why the depth is small and why rlist_score() charges for the
		 * cells examined as well as the ranges and the rows.
		 *
		 * Forcing the order directly one to three steps finer than the closed
		 * form is worth 30-48% at 6'-30' on the catalogue and 32% on an
		 * ObsCore-shaped relation *in execution time alone* -- real and
		 * measured, with the range count unchanged.  That is not the whole
		 * bill, though: each extra probe is itself an enumeration, paid at
		 * plan time, and it does not amortise unless the same (ra, dec,
		 * radius) recurs often enough to hit sc_cover_compute()'s caller's
		 * memoised cache.  Measured in total (plan + execution) time against
		 * 1,456 distinct query centres -- i.e. the cache providing no
		 * reuse, the realistic case for a service answering different
		 * users' cones -- probe_orders = 3 is a net loss at several radii
		 * (6', 30', 1 degree) relative to not probing at all, and even
		 * probe_orders = 1 does not uniformly win once probe_split_cost
		 * varies.  See GIST_REGION_DESIGN.md's probe-loop decoupling round.
		 * probe_split_cost exists so that whoever tunes this for a workload
		 * where it does amortise (a repeated query shape, or an offline
		 * covering build) calibrates the probe loop's own enumeration cost
		 * without also detuning the descent's unrelated split/keep decision
		 * or its SC_PROBE_MIN guard below, which used to share split_cost
		 * with it -- that coupling bug is fixed here regardless of whether
		 * probing itself is worth enabling for any given workload.
		 */
		sc_cover_params pk = *p;
		rlist_t		best = {0};
		double		best_cost = INFINITY;
		double		cand_rows = 0;
		int			best_k = -1,
					k0;

		k0 = (p->force_order >= 0) ? p->force_order : choose_order(r, d, p, &rho);

		for (int k = k0; k <= Min(k0 + sc_order_probe, p->max_order); k++)
		{
			rlist_t		cand = {0};
			int			st = 0;
			double		cost;

			pk.force_order = k;
			if (cover_cone_direct(r, d, &pk, &cand, &st, NULL) < 0)
			{
				if (cand.a)
					SC_FREE(cand.a);
				break;
			}
			steps += st;
			cost = rlist_score(&cand, d, p, st, p->probe_split_cost, r->area, &cand_rows);
			if (cost < best_cost)
			{
				if (best.a)
					SC_FREE(best.a);
				best = cand;
				best_cost = cost;
				best_k = k;
			}
			else
			{
				if (cand.a)
					SC_FREE(cand.a);
				break;			/* refining has stopped paying */
			}
			if (p->force_order >= 0)
				break;			/* the caller asked for exactly this order */

			/*
			 * Each further probe costs another enumeration -- about four times
			 * the cells of the one just done -- so it is only worth making
			 * when the rows in this covering dwarf that.  A one-arcsecond cone
			 * covers many times its own area but still holds a handful of
			 * rows: there is nothing there to win back, and the probe would be
			 * pure plan-time loss.
			 */
			if (cand_rows < SC_PROBE_MIN * (st + 1) * fmax(p->probe_split_cost, 1e-3))
				break;
		}

		if (best_k >= 0)
		{
			if (kept.a)
				SC_FREE(kept.a);
			kept = best;
			deepest = best_k;
			order = best_k;
			goto finish;
		}
		kept.n = 0;				/* fell back: start the descent clean */
	}

	{
		seed_t		sd;
		int			so = (p->use_seed) ? seed_cone(r, &sd) : -1;

		if (so >= 0)
		{
			for (int i = 0; i < sd.n; i++)
			{
				double		fo;
				sc_class	cls = sc_region_classify(r, so, sd.pix[i], &fo);

				steps++;
				if (cls == SC_OUT)
					continue;
				nr++;
				if (so > deepest)
					deepest = so;
				if (cls == SC_IN)
					rlist_add(&kept, sc_pix_lo(so, sd.pix[i]), sc_pix_hi(so, sd.pix[i]));
				else
				{
					cand_t		c = {sd.pix[i], so, 0};

					c.pot = potential(r, sc_density_rows(d, sc_pix_lo(so, sd.pix[i]), sc_pix_hi(so, sd.pix[i])), fo, so);
					heap_push(&h, c);
				}
			}
			goto refine;
		}
	}

	for (int f = 0; f < 12; f++)
	{
		double		fo;
		sc_class	cls = sc_region_classify(r, 0, f, &fo);

		steps++;
		if (cls == SC_OUT)
			continue;
		nr++;
		if (cls == SC_IN)
			rlist_add(&kept, sc_pix_lo(0, f), sc_pix_hi(0, f));
		else
		{
			cand_t		c = {f, 0, 0};

			c.pot = potential(r, sc_density_rows(d, sc_pix_lo(0, f), sc_pix_hi(0, f)), fo, 0);
			heap_push(&h, c);
		}
	}

refine:
	while (h.n > 0)
	{
		cand_t		P = heap_pop(&h);
		sc_class	cls[4];
		double		fo[4],
					e[4];
		int			kept_mask = 0,
					nkept = 0,
					runs = 0,
					delta,
					accept = 0;
		double		removed = 0,
					gain;
		int			co = P.order + 1;

		if (P.order >= p->max_order || steps + 4 > p->max_steps)
		{
			rlist_add(&kept, sc_pix_lo(P.order, P.pix), sc_pix_hi(P.order, P.pix));
			if (P.order > deepest)
				deepest = P.order;
			continue;
		}

		for (int c = 0; c < 4; c++)
		{
			int64_t		cp = 4 * P.pix + c;

			cls[c] = sc_region_classify(r, co, cp, &fo[c]);
			steps++;
			e[c] = (cls[c] == SC_IN) ? 0.0
				: sc_density_rows(d, sc_pix_lo(co, cp), sc_pix_hi(co, cp));
			if (cls[c] == SC_OUT)
				removed += e[c];
			else
			{
				kept_mask |= 1 << c;
				nkept++;
				if (c == 0 || !(kept_mask & (1 << (c - 1))))
					runs++;
			}
		}

		if (nkept == 0)
		{
			nr--;				/* conservative parent, no child intersects */
			continue;
		}

		delta = runs - 1;
		gain = removed - p->range_cost * delta;
		if (delta > 0 && nr + delta > p->max_ranges)
			accept = 0;
		else if (gain > p->split_cost)
			accept = 1;
		else if (delta <= 0 && P.pot > p->range_cost)
			accept = 1;			/* no extra ranges now, worth looking deeper */
		if (!accept && order_area(P.order) > area_cap)
			accept = 1;			/* geometric guard */

		TRACE("o%-2d pix %-12lld pot %10.3f cls %d%d%d%d removed %9.3f delta %d gain %9.3f -> %s\n",
			  P.order, (long long) P.pix, P.pot, cls[0], cls[1], cls[2], cls[3],
			  removed, delta, gain, accept ? "split" : "keep");
		if (!accept)
		{
			rlist_add(&kept, sc_pix_lo(P.order, P.pix), sc_pix_hi(P.order, P.pix));
			if (P.order > deepest)
				deepest = P.order;
			continue;
		}

		nr += delta;
		for (int c = 0; c < 4; c++)
		{
			int64_t		cp = 4 * P.pix + c;

			if (cls[c] == SC_IN)
			{
				rlist_add(&kept, sc_pix_lo(co, cp), sc_pix_hi(co, cp));
				if (co > deepest)
					deepest = co;
			}
			else if (cls[c] == SC_PARTIAL)
			{
				cand_t		cc = {cp, co, 0};

				cc.pot = potential(r, e[c], fo[c], co);
				heap_push(&h, cc);
			}
		}
	}
	if (h.a)
		SC_FREE(h.a);

finish:
	out->steps = steps;
	out->deepest = deepest;
	out->rho = rho;
	out->order = order;
	if (kept.n == 0)
	{
		if (kept.a)
			SC_FREE(kept.a);
		return;
	}

	/* sort, merge adjacent */
	qsort(kept.a, kept.n, sizeof(sc_range), range_cmp);
	{
		int			m = 0;

		for (int i = 1; i < kept.n; i++)
		{
			if (kept.a[i].lo <= kept.a[m].hi + 1)
			{
				if (kept.a[i].hi > kept.a[m].hi)
					kept.a[m].hi = kept.a[i].hi;
			}
			else
				kept.a[++m] = kept.a[i];
		}
		kept.n = m + 1;
	}

	merge_gaps(&kept, d, p, area_cap);

	out->n = kept.n;
	out->r = kept.a;
	for (int i = 0; i < kept.n; i++)
	{
		out->exp_rows += sc_density_rows(d, kept.a[i].lo, kept.a[i].hi);
		out->area += ((double) (kept.a[i].hi - kept.a[i].lo) + 1.0) * SC_PIX29_AREA;
	}
}

void
sc_cover_free(sc_cover *c)
{
	if (c->r)
		SC_FREE(c->r);
	c->r = NULL;
	c->n = 0;
}
