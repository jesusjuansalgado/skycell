/*
 * Brute-force validation of sc_cover_compute():
 *   - no false negatives: every catalogue point inside the region has its
 *     order-29 cell inside one of the ranges (cones, convex and non-convex polygons,
 *     including poles, RA wrap-around and face boundaries);
 *   - reports ranges, steps, false-positive fraction and timing, for a
 *     uniform density model and a histogram density model.
 * Build: cc -O2 -o cover_selftest cover_selftest.c ../src/cover.c ../src/healpix.c -lm
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "../src/cover.h"

static uint64_t rs = 0x9E3779B97F4A7C15ULL;
static double urand(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (rs >> 11) * (1.0 / 9007199254740992.0); }
static double gauss(void) { return sqrt(-2 * log(urand() + 1e-300)) * cos(2 * M_PI * urand()); }

#define NPTS 2000000
static double ra[NPTS], de[NPTS];
static int64_t cell[NPTS], sorted[NPTS];
static int cmp64(const void *a, const void *b) { int64_t x = *(const int64_t *) a, y = *(const int64_t *) b; return (x > y) - (x < y); }

static int
in_ranges(const sc_cover *c, int64_t x)
{
	int lo = 0, hi = c->n - 1;
	while (lo <= hi)
	{
		int mid = (lo + hi) / 2;
		if (x < c->r[mid].lo) hi = mid - 1;
		else if (x > c->r[mid].hi) lo = mid + 1;
		else return 1;
	}
	return 0;
}

/* clustered catalogue: 40% uniform, 60% in 30 Gaussian blobs incl. poles and RA=0 */
static void
make_points(void)
{
	double cra[30], cde[30], sig[30];
	for (int k = 0; k < 30; k++)
	{
		cra[k] = 360 * urand(); cde[k] = asin(2 * urand() - 1) * 180 / M_PI; sig[k] = 0.05 + 2 * urand();
	}
	cde[0] = 89.9; cde[1] = -89.95; cra[2] = 0.01; cde[2] = 10; cde[3] = 41.81; cra[3] = 45;
	for (int i = 0; i < NPTS; i++)
	{
		if (urand() < 0.4) { ra[i] = 360 * urand(); de[i] = asin(2 * urand() - 1) * 180 / M_PI; }
		else
		{
			int k = (int) (30 * urand());
			double d = cde[k] + sig[k] * gauss();
			double a = cra[k] + sig[k] * gauss() / fmax(cos(cde[k] * M_PI / 180), 0.01);
			if (d > 90) { d = 180 - d; a += 180; }
			if (d < -90) { d = -180 - d; a += 180; }
			a = fmod(a, 360); if (a < 0) a += 360;
			ra[i] = a; de[i] = d;
		}
		cell[i] = sc_ang2pix(SC_MAX_ORDER, ra[i], de[i]);
		sorted[i] = cell[i];
	}
	qsort(sorted, NPTS, sizeof(int64_t), cmp64);
}


/*
 * Non-convex polygon reference, independent of cover.c: shapes are drawn in
 * the gnomonic plane tangent at their own centre c (not the vertex mean the
 * library projects from), and membership is the crossing-number rule there.
 */
typedef struct { double x, y; } xy;
typedef struct { sc_vec3 c, e1, e2; } frame3;

static frame3
frame_at(double ra_deg, double dec_deg)
{
	frame3 f;
	double nn;
	f.c = sc_radec2vec(ra_deg, dec_deg);
	f.e1 = (fabs(f.c.z) < 0.9) ? (sc_vec3) {-f.c.y, f.c.x, 0} : (sc_vec3) {0, -f.c.z, f.c.y};
	nn = sqrt(sc_dot(f.e1, f.e1));
	f.e1.x /= nn; f.e1.y /= nn; f.e1.z /= nn;
	f.e2 = sc_cross(f.c, f.e1);
	return f;
}

static sc_vec3
from_plane(const frame3 *f, xy p)
{
	sc_vec3 v = {f->c.x + p.x * f->e1.x + p.y * f->e2.x, f->c.y + p.x * f->e1.y + p.y * f->e2.y,
				 f->c.z + p.x * f->e1.z + p.y * f->e2.z};
	double nn = sqrt(sc_dot(v, v));
	v.x /= nn; v.y /= nn; v.z /= nn;
	return v;
}

static xy
to_plane(const frame3 *f, sc_vec3 v)
{
	double w = sc_dot(v, f->c);
	return (xy) {sc_dot(v, f->e1) / w, sc_dot(v, f->e2) / w};
}

/* crossing number: 1 inside, 0 outside; *dist gets the distance to the ring */
static int
ref_inside(const xy *P, int n, xy q, double *dist)
{
	int in = 0;
	double d = INFINITY;
	for (int i = 0, j = n - 1; i < n; j = i++)
	{
		double ux = P[i].x - P[j].x, uy = P[i].y - P[j].y;
		double t = ((q.x - P[j].x) * ux + (q.y - P[j].y) * uy) / (ux * ux + uy * uy);
		t = t < 0 ? 0 : (t > 1 ? 1 : t);
		d = fmin(d, hypot(q.x - P[j].x - t * ux, q.y - P[j].y - t * uy));
		if ((P[i].y > q.y) != (P[j].y > q.y) &&
			q.x < P[j].x + (q.y - P[j].y) * ux / uy)
			in = !in;
	}
	*dist = d;
	return in;
}

/*
 * Centre of mass, by brute force: the integral of (X e1 + Y e2 + c) /
 * (1 + X^2 + Y^2)^2 over the polygon in the test's plane at c, on the fan
 * from the origin, every triangle cut into m x m and each piece sampled at
 * its centroid.  Slow and plain, but nothing like the library's code.
 */
static sc_vec3
ref_centroid(const frame3 *f, const xy *P, int n, int m)
{
	double i0 = 0, ix = 0, iy = 0;
	for (int i = 0; i < n; i++)
	{
		xy a = P[i], b = P[(i + 1) % n];
		double area = 0.5 * (a.x * b.y - b.x * a.y) / ((double) m * m);
		for (int u = 0; u < m; u++)
			for (int v = 0; u + v < m; v++)
				for (int up = 0; up < 2; up++)
				{
					/* barycentric centroid of the sub-triangle (u, v) pointing up or down */
					double s1, s2, x, y, w;
					if (up) { if (u + v + 1 >= m) continue; s1 = (u + 2.0 / 3) / m; s2 = (v + 2.0 / 3) / m; }
					else { s1 = (u + 1.0 / 3) / m; s2 = (v + 1.0 / 3) / m; }
					x = s1 * a.x + s2 * b.x; y = s1 * a.y + s2 * b.y;
					w = 1 + x * x + y * y;
					i0 += area / (w * w); ix += area * x / (w * w); iy += area * y / (w * w);
				}
	}
	return from_plane(f, (xy) {ix / i0, iy / i0});
}

/* shape k in unit plane coordinates: L, U, comb, or a random star */
static int
make_shape(int k, xy *P)
{
	static const xy L[] = {{-1, -1}, {1, -1}, {1, -0.4}, {-0.4, -0.4}, {-0.4, 1}, {-1, 1}};
	static const xy U[] = {{-1, -1}, {1, -1}, {1, 1}, {0.4, 1}, {0.4, -0.4}, {-0.4, -0.4}, {-0.4, 1}, {-1, 1}};
	int n = 0;
	switch (k % 4)
	{
		case 0: for (int i = 0; i < 6; i++) P[n++] = L[i]; break;
		case 1: for (int i = 0; i < 8; i++) P[n++] = U[i]; break;
		case 2:					/* comb: five teeth pointing up */
			P[n++] = (xy) {-1, -1}; P[n++] = (xy) {1, -1};
			for (int t = 4; t >= 0; t--)
			{
				double x0 = -1 + 0.4 * t;
				P[n++] = (xy) {x0 + 0.4, 1}; P[n++] = (xy) {x0 + 0.2, 1};
				if (t > 0) { P[n++] = (xy) {x0 + 0.2, -0.5}; P[n++] = (xy) {x0, -0.5}; }
			}
			P[n++] = (xy) {-1, 1};
			break;
		default:				/* star-shaped about the origin: always simple */
			n = 5 + (int) (20 * urand());
			for (int i = 0; i < n; i++)
			{
				double a = 2 * M_PI * (i + 0.8 * urand()) / n, r = 0.2 + 0.8 * urand();
				P[i] = (xy) {r * cos(a), r * sin(a)};
			}
	}
	return n;
}


/* ------------------------------------------------------------------ */
/* composite regions: random unions, intersections, differences, NOTs   */
/* ------------------------------------------------------------------ */

/* a point at angle rho from c, in direction az */
static sc_vec3
sc_scale(sc_vec3 a, double k)
{
	sc_vec3 r = {a.x * k, a.y * k, a.z * k};
	return r;
}

static sc_vec3
sc_add(sc_vec3 a, sc_vec3 b)
{
	sc_vec3 r = {a.x + b.x, a.y + b.y, a.z + b.z};
	return r;
}

static sc_vec3
point_at(sc_vec3 c, double rho, double az)
{
	sc_vec3 e1 = (fabs(c.z) < 0.9) ? (sc_vec3) {-c.y, c.x, 0} : (sc_vec3) {0, -c.z, c.y}, e2, pt;
	double nn = sqrt(sc_dot(e1, e1));
	e1.x /= nn; e1.y /= nn; e1.z /= nn;
	e2 = sc_cross(c, e1);
	pt.x = cos(rho) * c.x + sin(rho) * (cos(az) * e1.x + sin(az) * e2.x);
	pt.y = cos(rho) * c.y + sin(rho) * (cos(az) * e1.y + sin(az) * e2.y);
	pt.z = cos(rho) * c.z + sin(rho) * (cos(az) * e1.z + sin(az) * e2.z);
	return pt;
}

static void
vec_radec(sc_vec3 v, double *a, double *d)
{
	*d = atan2(v.z, hypot(v.x, v.y)) * 180 / M_PI;
	*a = atan2(v.y, v.x) * 180 / M_PI;
	if (*a < 0) *a += 360;
}

/*
 * An order-29 cell on the edge of cell (order, pix): its index within the
 * cell has x (even bits) or y (odd bits) all 0 or all 1.  Those are where a
 * cell's own boundary runs, so where a class test that reads only corners and
 * edge midpoints could be wrong.
 */
static int64_t
edge_subcell(int order, int64_t pix)
{
	int k = SC_MAX_ORDER - order, side = (int) (4 * urand());
	int64_t m = ((int64_t) 1 << k) - 1, a = (int64_t) (urand() * (double) (m + 1)), x, y, t = 0;

	x = (side == 0) ? 0 : (side == 1) ? m : a;
	y = (side == 2) ? 0 : (side == 3) ? m : a;
	for (int b = 0; b < k; b++)
		t |= ((x >> b) & 1) << (2 * b) | ((y >> b) & 1) << (2 * b + 1);
	return (pix << (2 * k)) + t;
}

/* leaves kept for sampling points round them */
#define MAXLEAF 64
static sc_vec3 leaf_c[MAXLEAF];
static double leaf_r[MAXLEAF];
static int nleaf;
/* build leaves without the covering tables, as the SQL membership path does */
static int leaf_lite;

/* a cone, a convex polygon or a non-convex one, round (cra, cde), size in rad */
static int
make_leaf(sc_region *r, double cra, double cde, double size)
{
	int kind = (int) (3 * urand());

	if (nleaf < MAXLEAF)
	{
		leaf_c[nleaf] = sc_radec2vec(cra, cde);
		leaf_r[nleaf] = size * 1.5;
		nleaf++;
	}
	if (kind == 0)
		return sc_region_cone(r, cra, cde, size * 180 / M_PI, !leaf_lite) == NULL;
	{
		xy P[40];
		double pra[40], pde[40];
		frame3 f = frame_at(cra, cde);
		double rot = 2 * M_PI * urand();
		int n;

		if (kind == 1)
		{
			n = 3 + (int) (4 * urand());
			for (int i = 0; i < n; i++)
			{
				double a = 2 * M_PI * (i + 0.3 * urand()) / n;
				P[i] = (xy) {cos(a), sin(a)};
			}
		}
		else
			n = make_shape((int) (4 * urand()), P);
		for (int i = 0; i < n; i++)
		{
			xy t = {size * (P[i].x * cos(rot) - P[i].y * sin(rot)), size * (P[i].x * sin(rot) + P[i].y * cos(rot))};
			vec_radec(from_plane(&f, t), &pra[i], &pde[i]);
		}
		if (sc_region_poly(r, n, pra, pde, !leaf_lite) != NULL)
		{
			sc_region_free(r);
			return sc_region_cone(r, cra, cde, size * 180 / M_PI, !leaf_lite) == NULL;
		}
		return 1;
	}
}

/*
 * Reference areas for the overlap tests, sharing no code with cover.c: convex
 * polygons as long double vertex lists, clipped by a polygon's half-spaces
 * (Sutherland-Hodgman) and measured by Girard's theorem over a fan.
 */
typedef struct { long double x, y, z; } lvec;
typedef struct { int n; lvec v[32]; } lpoly;

static long double ldot(lvec a, lvec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static lvec lcross(lvec a, lvec b) { return (lvec) {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

static lpoly
lpoly_of(const sc_region *r)
{
	lpoly p = {0};

	p.n = r->nv;
	for (int i = 0; i < r->nv; i++)
		p.v[i] = (lvec) {r->v[i].x, r->v[i].y, r->v[i].z};
	return p;
}

static double
lpoly_area(const lpoly *p)
{
	long double a = 0;

	for (int i = 1; i + 1 < p->n; i++)
	{
		lvec u = p->v[0], v = p->v[i], w = p->v[i + 1];
		a += 2 * atan2l(ldot(u, lcross(v, w)), 1 + ldot(u, v) + ldot(v, w) + ldot(w, u));
	}
	return (double) a;
}

/* p clipped by the half-spaces n . x >= 0 of polygons b and (if given) c */
static double
lpoly_area_clipped(lpoly p, const sc_region *b, const sc_region *c)
{
	for (int pass = 0; pass < 2; pass++)
	{
		const sc_region *r = pass ? c : b;

		if (r == NULL)
			continue;
		for (int e = 0; e < r->nv && p.n > 0; e++)
		{
			lvec nn = {r->n[e].x, r->n[e].y, r->n[e].z};
			lpoly o = {0};

			for (int i = 0; i < p.n; i++)
			{
				lvec a = p.v[i], bb = p.v[(i + 1) % p.n];
				long double da = ldot(nn, a), db = ldot(nn, bb);

				if (da >= 0)
					o.v[o.n++] = a;
				if ((da >= 0) != (db >= 0))
				{
					long double w = da - db, len;
					lvec x = {(da * bb.x - db * a.x) / w, (da * bb.y - db * a.y) / w, (da * bb.z - db * a.z) / w};

					len = sqrtl(ldot(x, x));
					o.v[o.n++] = (lvec) {x.x / len, x.y / len, x.z / len};
				}
			}
			p = o;
		}
	}
	return p.n >= 3 ? lpoly_area(&p) : 0;
}

/*
 * The intersection of two caps (radii r1, r2, centres d apart): two sectors
 * less twice the triangle (centre, centre, crossing), its angles by the
 * half-angle formula and its excess by l'Huilier's, so that nothing cancels
 * for small caps.
 */
static double
cap_lens(double r1, double r2, double d)
{
	long double a = r1, b = r2, c = d, s = (a + b + c) / 2, p1, p2, E;

	if (d >= r1 + r2)
		return 0;
	if (d <= fabs(r1 - r2))
		return 4 * M_PI * pow(sin(fmin(r1, r2) / 2), 2);
	p1 = 2 * atan2l(sqrtl(sinl(s - a) * sinl(s - c)), sqrtl(sinl(s) * sinl(s - b)));
	p2 = 2 * atan2l(sqrtl(sinl(s - b) * sinl(s - c)), sqrtl(sinl(s) * sinl(s - a)));
	E = 4 * atanl(sqrtl(tanl(s / 2) * tanl((s - a) / 2) * tanl((s - b) / 2) * tanl((s - c) / 2)));
	return (double) (4 * p1 * sinl(a / 2) * sinl(a / 2) + 4 * p2 * sinl(b / 2) * sinl(b / 2) - 2 * E);
}

/* a random composite of depth <= depth round (cra, cde) */
static int
make_composite(sc_region *r, double cra, double cde, double size, int depth)
{
	sc_region kids[3];
	int op, n;

	if (depth == 0)
		return make_leaf(r, cra, cde, size);
	op = SC_REGION_UNION + (int) (4 * urand());
	n = (op == SC_REGION_NOT) ? 1 : (op == SC_REGION_DIFFERENCE) ? 2 : 2 + (int) (2 * urand());
	for (int i = 0; i < n; i++)
	{
		/* kids overlapping, and a hair apart now and then */
		double off = size * (i == 0 ? 0 : 0.3 + 0.9 * urand()), az = 2 * M_PI * urand();
		double ka, kd;
		vec_radec(point_at(sc_radec2vec(cra, cde), off, az), &ka, &kd);
		if (!make_composite(&kids[i], ka, kd, size * (0.4 + 0.8 * urand()),
							urand() < 0.5 ? depth - 1 : 0))
		{
			for (int j = 0; j <= i; j++) sc_region_free(&kids[j]);
			return 0;
		}
	}
	if (sc_region_combine(r, op, kids, n) != NULL)
	{
		sc_region_free(r);
		return 0;
	}
	return 1;
}

int
main(void)
{
	int64_t bounds[1001];
	sc_density dens_hist = {NPTS, 1001, bounds}, dens_uni = {NPTS, 0, NULL};
	double radii[] = {1.0 / 3600, 10.0 / 3600, 1.0 / 60, 0.1, 0.5, 1, 3, 10, 45, 120};
	int failures = 0;

	make_points();
	for (int i = 0; i <= 1000; i++)
		bounds[i] = sorted[(int64_t) i * (NPTS - 1) / 1000];

	/* SC_SELFTEST_PAIRS=1: only the region-against-region pairs and the
	 * integration (for profiling); SC_SELFTEST_INT=1: only the integration */
	if (getenv("SC_SELFTEST_INT"))
		goto integration;
	if (getenv("SC_SELFTEST_WIDE"))
		goto wide;
	if (getenv("SC_SELFTEST_PAIRS"))
		goto pairs;

	printf("%-8s %-5s %7s %7s %8s %6s %9s %9s %9s %8s\n", "radius", "model", "queries", "ranges", "steps", "order", "true", "covered", "fp_frac", "us/cov");
	for (int ri = 0; ri < 10; ri++)
		for (int model = 0; model < 2; model++)
		{
			int nq = ri < 6 ? 60 : 12;
			double tot_ranges = 0, tot_steps = 0, tot_true = 0, tot_cov = 0, tot_us = 0, tot_order = 0;
			sc_cover_params p;
			sc_cover_params_default(&p);

			rs = 12345 + ri;		/* same query centres for both models */
			for (int q = 0; q < nq; q++)
			{
				sc_region r;
				sc_cover c;
				double qra, qde;
				int ntrue = 0, ncov = 0;
				clock_t t0;

				if (q % 3 == 0) { int k = (int) (urand() * NPTS); qra = ra[k]; qde = de[k]; }
				else if (q % 3 == 1) { qra = 360 * urand(); qde = asin(2 * urand() - 1) * 180 / M_PI; }
				else { qra = (urand() < 0.5) ? 0.0 : 45.0 * (int) (8 * urand()); qde = (urand() < 0.5) ? 90 - 1e-4 * urand() : 41.8103148958; }

				sc_region_cone(&r, qra, qde, radii[ri], true);
				t0 = clock();
				for (int rep = 0; rep < 5; rep++)
				{
					if (rep) sc_cover_free(&c);
					sc_cover_compute(&r, model ? &dens_hist : &dens_uni, &p, &c);
				}
				tot_us += (double) (clock() - t0) / CLOCKS_PER_SEC * 1e6 / 5;

				for (int i = 0; i < NPTS; i++)
				{
					int inr = in_ranges(&c, cell[i]);
					if (inr) ncov++;
					if (sc_region_contains(&r, sc_radec2vec(ra[i], de[i])))
					{
						ntrue++;
						if (!inr) { failures++; if (failures < 10) printf("FALSE NEGATIVE r=%g at (%g,%g) point (%g,%g)\n", radii[ri], qra, qde, ra[i], de[i]); }
					}
				}
				if (getenv("SC_VERBOSE") && ncov - ntrue > 100)
					printf("   outlier r=%g model=%d q=%d at (%.6f,%.6f): true %d covered %d ranges %d steps %d deepest %d exp_rows %.1f\n",
						   radii[ri], model, q, qra, qde, ntrue, ncov, c.n, c.steps, c.deepest, c.exp_rows);
				tot_ranges += c.n; tot_steps += c.steps; tot_true += ntrue; tot_cov += ncov; tot_order += c.deepest;
				sc_cover_free(&c);
			}
			printf("%-8.4g %-5s %7d %7.1f %8.0f %6.1f %9.0f %9.0f %9.3f %8.1f\n", radii[ri], model ? "hist" : "unif", nq,
				   tot_ranges / nq, tot_steps / nq, tot_order / nq, tot_true / nq, tot_cov / nq,
				   tot_cov > 0 ? 1 - tot_true / tot_cov : 0, tot_us / nq);
		}

	/* convex polygons: random quadrilaterals / pentagons around random centres */
	{
		int nq = 150, fp_q = 0;
		double tot_true = 0, tot_cov = 0, tot_ranges = 0;
		sc_cover_params p;
		sc_cover_params_default(&p);
		for (int q = 0; q < nq; q++)
		{
			double cra = 360 * urand(), cde = asin(2 * urand() - 1) * 180 / M_PI, size = pow(10, -3 + 4 * urand());
			double pra[6], pde[6];
			int nv = 3 + q % 4;
			sc_region r;
			sc_cover c;
			const char *err;
			int ntrue = 0, ncov = 0;
			if (q % 10 == 0) cde = 89.99;
			for (int v = 0; v < nv; v++)
			{
				double ang = 2 * M_PI * v / nv + 0.2 * urand();
				pde[v] = cde + size * sin(ang);
				pra[v] = cra + size * cos(ang) / fmax(cos(cde * M_PI / 180), 1e-3);
				if (pde[v] > 90) pde[v] = 90;
			}
			if ((err = sc_region_poly(&r, nv, pra, pde, true)) != NULL) { fp_q++; sc_region_free(&r); continue; }
			sc_cover_compute(&r, &dens_hist, &p, &c);
			for (int i = 0; i < NPTS; i++)
			{
				int inr = in_ranges(&c, cell[i]);
				if (inr) ncov++;
				if (sc_region_contains(&r, sc_radec2vec(ra[i], de[i])))
				{
					ntrue++;
					if (!inr) { failures++; if (failures < 10) printf("POLY FALSE NEGATIVE size=%g\n", size); }
				}
			}
			tot_true += ntrue; tot_cov += ncov; tot_ranges += c.n;
			sc_cover_free(&c); sc_region_free(&r);
		}
		printf("polygons: %d built (%d rejected), ranges %.1f, true %.0f covered %.0f (fp %.3f)\n",
			   nq - fp_q, fp_q, tot_ranges / (nq - fp_q), tot_true, tot_cov, tot_cov > 0 ? 1 - tot_true / tot_cov : 0);
	}

	/*
	 * Polygon sampling, the same idea as the disc sampling below but for the
	 * convex-polygon path (which is also what box() builds): polygons placed
	 * at the awkward places, with points drawn inside them -- most of them a
	 * hair inside an edge or a vertex, where a covering that is even slightly
	 * too small loses rows.  Every such point's cell must be in the covering.
	 */
	{
		int			npoly = 8000,
					bad = 0,
					built = 0;
		long		pts = 0;
		sc_cover_params p;

		sc_cover_params_default(&p);

		for (int q = 0; q < npoly; q++)
		{
			double		cra,
						cde,
						size = pow(10, -4 + 4.3 * urand());
			double		pra[8],
						pde[8];
			int			nv = 3 + q % 6;
			sc_region	r;
			sc_cover	c;
			sc_vec3		cen = {0, 0, 0};

			/* the places that break naive geometry */
			switch (q % 6)
			{
				case 0: cra = 360 * urand(); cde = 90 - size * urand(); break;      /* pole */
				case 1: cra = 360 * urand(); cde = -90 + size * urand(); break;
				case 2: cra = 360 * urand(); cde = 41.8103148958; break;            /* zone boundary */
				case 3: cra = size * (urand() - 0.5); cde = 90 * (2 * urand() - 1) * 0.98; break;  /* RA wrap */
				case 4: cra = 90.0 * (q % 4); cde = asin(2 * urand() - 1) * 180 / M_PI; break;     /* face edge */
				default: cra = 360 * urand(); cde = asin(2 * urand() - 1) * 180 / M_PI; break;
			}
			for (int v = 0; v < nv; v++)
			{
				double		ang = 2 * M_PI * v / nv + 0.3 * urand();

				pde[v] = cde + size * sin(ang);
				pra[v] = cra + size * cos(ang) / fmax(cos(cde * M_PI / 180), 1e-4);
				if (pde[v] > 90) pde[v] = 90;
				if (pde[v] < -90) pde[v] = -90;
			}
			if (sc_region_poly(&r, nv, pra, pde, true) != NULL)
				continue;				/* degenerate: not our case */
			built++;
			sc_cover_compute(&r, &dens_hist, &p, &c);

			/* the centroid of a convex spherical polygon is inside it */
			for (int v = 0; v < r.nv; v++)
			{
				cen.x += r.v[v].x; cen.y += r.v[v].y; cen.z += r.v[v].z;
			}
			{
				double	nn = sqrt(cen.x * cen.x + cen.y * cen.y + cen.z * cen.z);

				if (nn < 1e-12)
				{
					sc_cover_free(&c); sc_region_free(&r); continue;
				}
				cen.x /= nn; cen.y /= nn; cen.z /= nn;
			}

			for (int k = 0; k < 120; k++)
			{
				int			e = (int) (urand() * r.nv) % r.nv;
				double		t = urand(),
							u,
							nn;
				sc_vec3		a = r.v[e],
							b = r.v[(e + 1) % r.nv],
							edge,
							pt;

				/* a point on the edge arc, then pulled towards the interior */
				edge.x = a.x * (1 - t) + b.x * t;
				edge.y = a.y * (1 - t) + b.y * t;
				edge.z = a.z * (1 - t) + b.z * t;
				nn = sqrt(edge.x * edge.x + edge.y * edge.y + edge.z * edge.z);
				if (nn < 1e-12)
					continue;
				edge.x /= nn; edge.y /= nn; edge.z /= nn;

				/* half the points within a part per billion of the boundary */
				u = (k % 2) ? 1.0 - pow(10, -9 * urand()) : urand();
				pt.x = cen.x + u * (edge.x - cen.x);
				pt.y = cen.y + u * (edge.y - cen.y);
				pt.z = cen.z + u * (edge.z - cen.z);
				nn = sqrt(pt.x * pt.x + pt.y * pt.y + pt.z * pt.z);
				if (nn < 1e-12)
					continue;
				pt.x /= nn; pt.y /= nn; pt.z /= nn;

				if (!sc_region_contains(&r, pt))
					continue;			/* fell outside on rounding: not a miss */
				pts++;
				if (!in_ranges(&c, sc_vec2pix(SC_MAX_ORDER, pt)))
				{
					bad++;
					if (bad < 10)
						printf("POLY FALSE NEGATIVE: case %d size=%g nv=%d\n", q % 6, size, nv);
				}
			}
			sc_cover_free(&c);
			sc_region_free(&r);
		}
		printf("polygon sampling: %d polygons at poles/zone/wrap/face edges, %ld points inside, %d misses\n",
			   built, pts, bad);
		failures += bad;
	}


	/*
	 * Non-convex polygons: L, U, comb and random star shapes, from a few
	 * milliarcseconds to tens of degrees, at the awkward places.  Against the
	 * independent reference above: point membership (uniform and within a
	 * hair of the edges), area, every inside point covered, and CONTAINS /
	 * INTERSECTS for small triangles dropped around and across the notches.
	 * Points nearer the boundary than the library's 1e-12 slack, and region
	 * pairs the sampled reference cannot decide, are skipped, not scored.
	 */
	{
		int npoly = 1200, bad_in = 0, bad_cov = 0, bad_area = 0, bad_cr = 0, bad_ov = 0, bad_cen = 0, built = 0;
		double worst_cen = 0;
		long pts = 0, ins = 0, pairs = 0;
		double tot_parts = 0, tot_nv = 0, tot_true = 0, tot_cov = 0;
		sc_cover_params p;

		sc_cover_params_default(&p);
		rs = 4242;
		for (int q = 0; q < npoly; q++)
		{
			double cra, cde, size = pow(10, -6 + 6 * urand());	/* tangent-plane units ~ radians */
			xy P[40];
			double pra[40], pde[40], ref_area = 0;
			int n, ntrue = 0, ncov = 0;
			sc_region r;
			sc_cover c;
			frame3 f;
			const char *err;

			switch (q % 5)
			{
				case 0: cra = 360 * urand(); cde = 90 - 30 * size * urand(); break;	/* pole */
				case 1: cra = 360 * urand(); cde = 41.8103148958; break;			/* zone boundary */
				case 2: cra = 0; cde = 80 * (2 * urand() - 1); break;				/* RA wrap */
				case 3: cra = 90.0 * (q % 4); cde = asin(2 * urand() - 1) * 180 / M_PI; break;	/* face edge */
				default: cra = 360 * urand(); cde = asin(2 * urand() - 1) * 180 / M_PI; break;
			}
			if (cde > 90) cde = 90;
			f = frame_at(cra, cde);
			n = make_shape(q, P);
			{
				double rot = 2 * M_PI * urand();
				for (int i = 0; i < n; i++)
				{
					xy t = {size * (P[i].x * cos(rot) - P[i].y * sin(rot)), size * (P[i].x * sin(rot) + P[i].y * cos(rot))};
					sc_vec3 v = from_plane(&f, t);
					P[i] = t;
					pde[i] = atan2(v.z, hypot(v.x, v.y)) * 180 / M_PI;
					pra[i] = atan2(v.y, v.x) * 180 / M_PI;
				}
			}
			/* vertices as stored (degrees) and back, so both sides see the same ring */
			for (int i = 0; i < n; i++)
				P[i] = to_plane(&f, sc_radec2vec(pra[i], pde[i]));
			if (q % 2)
				for (int i = 0; i < n / 2; i++)		/* clockwise half the time */
				{
					double t;
					xy u = P[i]; P[i] = P[n - 1 - i]; P[n - 1 - i] = u;
					t = pra[i]; pra[i] = pra[n - 1 - i]; pra[n - 1 - i] = t;
					t = pde[i]; pde[i] = pde[n - 1 - i]; pde[n - 1 - i] = t;
				}
			if ((err = sc_region_poly(&r, n, pra, pde, true)) != NULL)
			{
				bad_in++;
				if (bad_in < 10) printf("NONCONVEX REJECTED: shape %d size=%g: %s\n", q % 4, size, err);
				sc_region_free(&r);
				continue;
			}
			built++;
			tot_parts += r.nparts > 0 ? r.nparts : 1;
			tot_nv += n;

			/* area: signed fan from c (each triangle rounds to ~1e-16 sr either way) */
			for (int i = 0; i < n; i++)
			{
				sc_vec3 a = sc_radec2vec(pra[i], pde[i]), b = sc_radec2vec(pra[(i + 1) % n], pde[(i + 1) % n]);
				ref_area += 2 * atan2(sc_dot(f.c, sc_cross(a, b)), 1 + sc_dot(f.c, a) + sc_dot(a, b) + sc_dot(b, f.c));
			}
			if (fabs(r.area - fabs(ref_area)) > 1e-9 * fabs(ref_area) + 1e-15 * n)
			{
				bad_area++;
				if (bad_area < 10) printf("NONCONVEX AREA: shape %d size=%g: %.17g vs %.17g\n", q % 4, size, r.area, fabs(ref_area));
			}

			/*
			 * centroid: midpoint sampling converges as 1/m^2, so compare
			 * m and 2m and take Richardson's (4 f(2m) - f(m)) / 3 as the
			 * reference: good to ~2e-10 of the size at a radian, ~1e-12 below
			 * a degree, against the library's ~1e-12 everywhere
			 */
			if (q % 4 == 0)
			{
				sc_vec3 a = ref_centroid(&f, P, n, 64), b = ref_centroid(&f, P, n, 128), got = sc_region_centroid(&r), ref;
				double err;
				ref = (sc_vec3) {(4 * b.x - a.x) / 3, (4 * b.y - a.y) / 3, (4 * b.z - a.z) / 3};
				err = sc_angle(got, ref) / size;
				worst_cen = fmax(worst_cen, err);
				if (err > 1e-9 && sc_angle(got, ref) > 1e-15)
				{
					bad_cen++;
					if (bad_cen < 10) printf("NONCONVEX CENTROID: shape %d size=%g off by %g of the size\n", q % 4, size, err);
				}
			}

			sc_cover_compute(&r, &dens_hist, &p, &c);
			for (int k = 0; k < 400; k++)
			{
				xy t;
				double d;
				int ref, got;
				sc_vec3 v;

				if (k % 2)
					t = (xy) {size * 1.1 * (2 * urand() - 1), size * 1.1 * (2 * urand() - 1)};
				else
				{
					/* a hair either side of an edge */
					int e = (int) (urand() * n) % n;
					xy a = P[e], b = P[(e + 1) % n];
					double u = urand(), len = hypot(b.x - a.x, b.y - a.y), off = size * pow(10, -9 * urand()) * (urand() < 0.5 ? 1 : -1);
					t = (xy) {a.x + u * (b.x - a.x) - off * (b.y - a.y) / len, a.y + u * (b.y - a.y) + off * (b.x - a.x) / len};
				}
				v = from_plane(&f, t);
				t = to_plane(&f, v);
				ref = ref_inside(P, n, t, &d);
				if (d < 1e-11)
					continue;
				pts++;
				got = sc_region_contains(&r, v);
				if (got != ref)
				{
					bad_in++;
					if (bad_in < 10) printf("NONCONVEX CONTAINS: shape %d size=%g d=%g ref=%d got=%d\n", q % 4, size, d / size, ref, got);
				}
				if (ref)
				{
					ins++;
					if (!in_ranges(&c, sc_vec2pix(SC_MAX_ORDER, v)))
					{
						bad_cov++;
						if (bad_cov < 10) printf("NONCONVEX FALSE NEGATIVE: shape %d size=%g\n", q % 4, size);
					}
				}
			}
			for (int i = 0; i < NPTS; i += 41)
			{
				int inr = in_ranges(&c, cell[i]);
				if (inr) ncov++;
				if (sc_region_contains(&r, sc_radec2vec(ra[i], de[i])))
				{
					ntrue++;
					if (!inr) { bad_cov++; if (bad_cov < 10) printf("NONCONVEX FALSE NEGATIVE (catalogue): shape %d\n", q % 4); }
				}
			}
			tot_true += ntrue; tot_cov += ncov;

			/* CONTAINS and INTERSECTS: small triangles around the shape */
			for (int k = 0; k < 12; k++)
			{
				xy T[3], m = {size * 1.1 * (2 * urand() - 1), size * 1.1 * (2 * urand() - 1)};
				double tra[3], tde[3], s2 = size * pow(10, -2 + 1.7 * urand()), dmin = INFINITY, step = 0;
				int all_in = 1, clear_out = 0, any_in = 0, gotc, goto_;
				sc_region tr;

				for (int i = 0; i < 3; i++)
				{
					double a = 2 * M_PI * (i + 0.5 * urand()) / 3;
					sc_vec3 v;
					T[i] = (xy) {m.x + s2 * cos(a), m.y + s2 * sin(a)};
					v = from_plane(&f, T[i]);
					tde[i] = atan2(v.z, hypot(v.x, v.y)) * 180 / M_PI;
					tra[i] = atan2(v.y, v.x) * 180 / M_PI;
					T[i] = to_plane(&f, sc_radec2vec(tra[i], tde[i]));
				}
				if (sc_region_poly(&tr, 3, tra, tde, false) != NULL) { sc_region_free(&tr); continue; }
				/* 256 samples per edge: inside by more than a step is inside for sure */
				for (int i = 0; i < 3; i++)
				{
					xy a = T[i], b = T[(i + 1) % 3];
					step = fmax(step, hypot(b.x - a.x, b.y - a.y) / 256);
					for (int j = 0; j < 256; j++)
					{
						double u = j / 256.0, d;
						int in = ref_inside(P, n, (xy) {a.x + u * (b.x - a.x), a.y + u * (b.y - a.y)}, &d);
						dmin = fmin(dmin, d);
						if (!in && d > 1e-9 * size) clear_out = 1;
						if (!in) all_in = 0;
						if (in && d > 1e-9 * size) any_in = 1;
					}
				}
				/* a shape vertex inside the triangle (crossing number on T) */
				for (int i = 0; i < n && !any_in; i++)
				{
					double d;
					if (ref_inside(T, 3, P[i], &d) && d > 1e-9 * size) any_in = 1;
				}
				gotc = sc_region_contains_region(&tr, &r);
				goto_ = sc_region_overlaps(&tr, &r);
				if ((all_in && dmin > step && !gotc) || (clear_out && gotc))
				{
					bad_cr++;
					if (bad_cr < 10) printf("NONCONVEX CONTAINS(tri): shape %d size=%g got=%d all_in=%d dmin/step=%g\n", q % 4, size, gotc, all_in, dmin / step);
				}
				if ((any_in && !goto_) || (!any_in && dmin > step && goto_))
				{
					bad_ov++;
					if (bad_ov < 10) printf("NONCONVEX INTERSECTS(tri): shape %d size=%g got=%d any_in=%d\n", q % 4, size, goto_, any_in);
				}
				pairs++;
				sc_region_free(&tr);
			}
			/* the shape is inside itself, and inside its bounding cap */
			{
				sc_region cap;
				sc_vec3 bc;
				double br;
				sc_region_bounding_cap(&r, &bc, &br);
				sc_region_cone(&cap, atan2(bc.y, bc.x) * 180 / M_PI, atan2(bc.z, hypot(bc.x, bc.y)) * 180 / M_PI,
							   br * 180 / M_PI * (1 + 1e-9) + 1e-12, false);
				if (!sc_region_contains_region(&r, &r) || !sc_region_contains_region(&r, &cap))
				{
					bad_cr++;
					if (bad_cr < 10) printf("NONCONVEX CONTAINS(self/cap): shape %d size=%g\n", q % 4, size);
				}
			}
			sc_cover_free(&c);
			sc_region_free(&r);
		}
		printf("non-convex: %d polygons (%.1f vertices, %.1f convex pieces), %ld points (%ld inside), "
			   "%ld region pairs; fp %.3f; centroid within %.1e of the size; misses: contains %d, covering %d, "
			   "area %d, centroid %d, CONTAINS %d, INTERSECTS %d\n",
			   built, tot_nv / built, tot_parts / built, pts, ins, pairs, tot_cov > 0 ? 1 - tot_true / tot_cov : 0,
			   worst_cen, bad_in, bad_cov, bad_area, bad_cen, bad_cr, bad_ov);
		failures += bad_in + bad_cov + bad_area + bad_cen + bad_cr + bad_ov;
	}

	/*
	 * Disc sampling: many cones at the awkward places (poles, the z=+-2/3
	 * zone boundary, RA wrap, face edges), 200 points sampled inside each
	 * (half of them near the rim); every point's cell must be covered.
	 * Exercises the fast small-cone seed and the base-cell descent.
	 */
	for (int use_seed = 1; use_seed >= 0; use_seed--)
	{
		int ncones = 30000, bad = 0;
		double steps = 0, us = 0, ranges = 0;
		sc_cover_params p;
		sc_density dens_u = {1e9, 0, NULL};
		sc_cover_params_default(&p);
		p.use_seed = use_seed;
		rs = 777;
		for (int q = 0; q < ncones; q++)
		{
			double cra, cde, r = pow(10, -7 + 6.3 * urand()) * 180 / M_PI;	/* ~0.02 mas .. 10 deg */
			sc_region reg;
			sc_cover c;
			clock_t t0;
			switch (q % 6)
			{
				case 0: cra = 360 * urand(); cde = asin(2 * urand() - 1) * 180 / M_PI; break;
				case 1: cra = 360 * urand(); cde = (urand() < 0.5 ? 1 : -1) * (90 - pow(10, -6 + 6 * urand())); break;
				case 2: cra = 360 * urand(); cde = (urand() < 0.5 ? 1 : -1) * (41.8103148958 + (urand() - 0.5) * 2 * r); break;
				case 3: cra = (urand() - 0.5) * 2 * r; cde = asin(2 * urand() - 1) * 180 / M_PI; break;
				case 4: cra = 45.0 * (int) (8 * urand()) + (urand() - 0.5) * r; cde = asin(2 * urand() - 1) * 180 / M_PI; break;
				default: cra = 360 * urand(); cde = (urand() < 0.5 ? 1 : -1) * (90 - r * urand()); break;
			}
			if (cde > 90) cde = 90;
			if (cde < -90) cde = -90;
			sc_region_cone(&reg, cra, cde, r, true);
			t0 = clock();
			sc_cover_compute(&reg, &dens_u, &p, &c);
			us += (double) (clock() - t0) / CLOCKS_PER_SEC * 1e6;
			steps += c.steps;
			ranges += c.n;
			for (int k = 0; k < 200; k++)
			{
				/* random point at angular distance rho <= r from the centre */
				double rho = (k < 100 ? sqrt(urand()) : 1 - 1e-9 * urand()) * r * M_PI / 180 * (1 - 1e-12);
				double az = 2 * M_PI * urand();
				sc_vec3 c0 = reg.center, e1, e2, pt;
				/* orthonormal basis around the centre */
				e1 = (fabs(c0.z) < 0.9) ? (sc_vec3) {-c0.y, c0.x, 0} : (sc_vec3) {0, -c0.z, c0.y};
				{ double nn = sqrt(sc_dot(e1, e1)); e1.x /= nn; e1.y /= nn; e1.z /= nn; }
				e2 = sc_cross(c0, e1);
				pt.x = cos(rho) * c0.x + sin(rho) * (cos(az) * e1.x + sin(az) * e2.x);
				pt.y = cos(rho) * c0.y + sin(rho) * (cos(az) * e1.y + sin(az) * e2.y);
				pt.z = cos(rho) * c0.z + sin(rho) * (cos(az) * e1.z + sin(az) * e2.z);
				if (!in_ranges(&c, sc_vec2pix(SC_MAX_ORDER, pt)))
				{
					bad++;
					if (bad < 10) printf("SEED=%d FALSE NEGATIVE cone (%.10f, %.10f, r=%g deg) case %d\n", use_seed, cra, cde, r, q % 6);
				}
			}
			sc_cover_free(&c);
		}
		printf("disc sampling (seed=%d): %d cones x 200 pts, %d misses; avg %.1f ranges, %.0f steps, %.2f us/cover\n",
			   use_seed, ncones, bad, ranges / ncones, steps / ncones, us / ncones);
		failures += bad;
	}

	/*
	 * Composites: every point inside one has its cell in the covering, for the
	 * catalogue and for points drawn round its leaves -- half of them a hair
	 * either side of a leaf's edge, where a NOT or a DIFFERENCE turns the
	 * leaf's inside into the composite's outside.  And the cell classes are
	 * honest: a cell called OUT holds no point of the region, and one the cap
	 * test calls IN holds no point outside it, for sampled points of random
	 * cells round the composite.
	 */
	{
		int ncomp = 1500, built = 0, bad_cov = 0, bad_out = 0, bad_in = 0;
		long pts = 0, cells = 0;
		double tot_ranges = 0, tot_true = 0, tot_cov = 0;
		sc_cover_params p;
		const char *opname[] = {"", "", "", "UNION", "INTERSECTION", "DIFFERENCE", "NOT"};

		sc_cover_params_default(&p);
		rs = 4242;
		for (int q = 0; q < ncomp; q++)
		{
			double cra, cde, size = pow(10, -5 + 4.5 * urand());
			sc_region r;
			sc_cover c;
			int ntrue = 0, ncov = 0;

			switch (q % 5)
			{
				case 0: cra = 360 * urand(); cde = 90 - 20 * size * 180 / M_PI * urand(); break;	/* pole */
				case 1: cra = 360 * urand(); cde = 41.8103148958; break;	/* zone boundary */
				case 2: cra = 0; cde = 80 * (2 * urand() - 1); break;		/* RA wrap */
				case 3: cra = 90.0 * (q % 4); cde = asin(2 * urand() - 1) * 180 / M_PI; break;	/* face edge */
				default: cra = 360 * urand(); cde = asin(2 * urand() - 1) * 180 / M_PI; break;
			}
			if (cde > 90) cde = 90;
			nleaf = 0;
			if (!make_composite(&r, cra, cde, size, 1 + q % 3))
				continue;
			built++;
			sc_cover_compute(&r, (q % 2) ? &dens_hist : &dens_uni, &p, &c);
			tot_ranges += c.n;

			/* the catalogue: only a NOT or a big region holds much of it */
			if (q % 10 == 0)
				for (int i = 0; i < NPTS; i++)
				{
					int inr = in_ranges(&c, cell[i]);
					if (inr) ncov++;
					if (sc_region_contains(&r, sc_radec2vec(ra[i], de[i])))
					{
						ntrue++;
						if (!inr) { bad_cov++; if (bad_cov < 10) printf("COMPOSITE FALSE NEGATIVE %s q=%d (catalogue)\n", opname[r.kind], q); }
					}
				}
			tot_true += ntrue; tot_cov += ncov;

			/* round the leaves: inside, outside, and on the edge of each */
			for (int l = 0; l < nleaf; l++)
				for (int k = 0; k < 400; k++)
				{
					double rho = (k < 200 ? urand() : 1 / 1.5 * (1 + (urand() - 0.5) * 2e-6)) * leaf_r[l];
					sc_vec3 pt = point_at(leaf_c[l], rho, 2 * M_PI * urand());
					pts++;
					if (sc_region_contains(&r, pt) && !in_ranges(&c, sc_vec2pix(SC_MAX_ORDER, pt)))
					{
						bad_cov++;
						if (bad_cov < 10) printf("COMPOSITE FALSE NEGATIVE %s q=%d size=%g leaf %d\n", opname[r.kind], q, size, l);
					}
				}

			/* the classes: random cells round a random leaf, 128 points in each */
			for (int k = 0; k < 400 && nleaf > 0; k++)
			{
				int l = (int) (nleaf * urand()), order = 2 + (int) (17 * urand());
				sc_vec3 at = point_at(leaf_c[l], leaf_r[l] * 1.2 * urand(), 2 * M_PI * urand());
				int64_t pix = sc_vec2pix(order, at);
				double fo;
				sc_class ct = sc_region_classify(&r, order, pix, &fo);
				sc_class cc = sc_region_classify_cap(&r, order, pix, &fo);
				int shift = 2 * (SC_MAX_ORDER - order);

				cells++;
				if (ct != SC_OUT && cc != SC_IN && cc != SC_OUT)
					continue;
				for (int j = 0; j < 128; j++)
				{
					/* half inside the cell, half on its edges */
					int64_t sub = (j % 2) ? edge_subcell(order, pix)
						: (pix << shift) + (int64_t) (urand() * (double) ((int64_t) 1 << shift));
					sc_vec3 v = sc_pix2vec(SC_MAX_ORDER, sub);
					int in = sc_region_contains(&r, v);

					if ((ct == SC_OUT || cc == SC_OUT) && in)
					{
						bad_out++;
						if (bad_out < 10) printf("COMPOSITE OUT CELL HOLDS A POINT %s q=%d order %d (%s)\n",
												 opname[r.kind], q, order, ct == SC_OUT ? "classify" : "cap");
						break;
					}
					if (cc == SC_IN && !in)
					{
						bad_in++;
						if (bad_in < 10) printf("COMPOSITE CAP IN CELL MISSES A POINT %s q=%d order %d\n", opname[r.kind], q, order);
						break;
					}
				}
			}
			sc_cover_free(&c);
			sc_region_free(&r);
		}
		printf("composites: %d built of %d, %.1f ranges; %ld points round the leaves, %d misses; "
			   "%ld cells classified, %d OUT cells holding a point, %d cap-IN cells missing one; "
			   "catalogue fp %.3f\n",
			   built, ncomp, tot_ranges / (built ? built : 1), pts, bad_cov, cells, bad_out, bad_in,
			   tot_cov > 0 ? 1 - tot_true / tot_cov : 0);
		failures += bad_cov + bad_out + bad_in;
	}

wide:
	/*
	 * Wide polygons whose vertex mean does not hold them: the same shapes,
	 * stretched to about 70 deg from their centre, with one edge near one end
	 * cut into 60 more vertices, which pulls the mean so far that the other
	 * end is more than 90 deg from it.  The library then handles the polygon
	 * round the centre of the smallest cap about its vertices.  Against the
	 * reference: membership (uniform, and a hair either side of the edges),
	 * every inside point covered, and the area.
	 */
	{
		int nwide = getenv("SC_SELFTEST_NWIDE") ? atoi(getenv("SC_SELFTEST_NWIDE")) : 300;
		int built = 0, fallback = 0, rejected = 0, bad_in = 0, bad_cov = 0, bad_area = 0;
		long pts = 0;
		sc_cover_params p;

		sc_cover_params_default(&p);
		rs = 9191;
		for (int q = 0; q < nwide; q++)
		{
			xy P0[40], P[120];
			double pra[120], pde[120], ref_area = 0, sx = 2.0 + 0.8 * urand(), sy = 0.3 + 0.5 * urand();
			double cra = 360 * urand(), cde = (60 * urand() - 30);
			int n0 = make_shape(q, P0), n = 0, e = 0;
			frame3 f = frame_at(cra, cde);
			sc_region r;
			sc_cover c;
			const char *err;
			sc_vec3 mean = {0, 0, 0};
			double md = 2;

			/* the edge whose midpoint is farthest left: cut it into 61 */
			for (int i = 1; i < n0; i++)
				if (P0[i].x + P0[(i + 1) % n0].x < P0[e].x + P0[(e + 1) % n0].x)
					e = i;
			for (int i = 0; i < n0; i++)
			{
				xy a = {P0[i].x * sx, P0[i].y * sy}, b = {P0[(i + 1) % n0].x * sx, P0[(i + 1) % n0].y * sy};

				P[n++] = a;
				if (i == e)
					for (int k = 1; k <= 60; k++)
						P[n++] = (xy) {a.x + (b.x - a.x) * k / 61.0, a.y + (b.y - a.y) * k / 61.0};
			}
			for (int i = 0; i < n; i++)
			{
				sc_vec3 v = from_plane(&f, P[i]);

				pde[i] = atan2(v.z, hypot(v.x, v.y)) * 180 / M_PI;
				pra[i] = atan2(v.y, v.x) * 180 / M_PI;
				mean = sc_add(mean, sc_radec2vec(pra[i], pde[i]));
			}
			for (int i = 0; i < n; i++)
				P[i] = to_plane(&f, sc_radec2vec(pra[i], pde[i]));
			for (int i = 0; i < n; i++)
				md = fmin(md, sc_dot(sc_radec2vec(pra[i], pde[i]), mean) / sqrt(sc_dot(mean, mean)));
			if (md <= 1e-9)
				fallback++;
			if ((err = sc_region_poly(&r, n, pra, pde, true)) != NULL)
			{
				rejected++;
				if (rejected < 10) printf("WIDE REJECTED: shape %d: %s\n", q % 4, err);
				sc_region_free(&r);
				continue;
			}
			built++;
			for (int i = 0; i < n; i++)
			{
				sc_vec3 a = sc_radec2vec(pra[i], pde[i]), b = sc_radec2vec(pra[(i + 1) % n], pde[(i + 1) % n]);

				ref_area += 2 * atan2(sc_dot(f.c, sc_cross(a, b)), 1 + sc_dot(f.c, a) + sc_dot(a, b) + sc_dot(b, f.c));
			}
			if (fabs(r.area - fabs(ref_area)) > 1e-9 * fabs(ref_area))
			{
				bad_area++;
				if (bad_area < 10) printf("WIDE AREA: shape %d: %.17g vs %.17g\n", q % 4, r.area, fabs(ref_area));
			}
			sc_cover_compute(&r, &dens_hist, &p, &c);
			for (int k = 0; k < 400; k++)
			{
				xy t;
				double d;
				int ref, got;
				sc_vec3 v;

				if (k % 2)
					t = (xy) {sx * 1.1 * (2 * urand() - 1), sy * 1.1 * (2 * urand() - 1)};
				else
				{
					int ed = (int) (urand() * n) % n;
					xy a = P[ed], b = P[(ed + 1) % n];
					double u = urand(), len = hypot(b.x - a.x, b.y - a.y), off = pow(10, -9 * urand()) * (urand() < 0.5 ? 1 : -1);

					t = (xy) {a.x + u * (b.x - a.x) - off * (b.y - a.y) / len, a.y + u * (b.y - a.y) + off * (b.x - a.x) / len};
				}
				v = from_plane(&f, t);
				t = to_plane(&f, v);
				ref = ref_inside(P, n, t, &d);
				if (d < 1e-10)
					continue;
				pts++;
				got = sc_region_contains(&r, v);
				if (got != ref)
				{
					bad_in++;
					if (bad_in < 10) printf("WIDE CONTAINS: shape %d d=%g ref=%d got=%d\n", q % 4, d, ref, got);
				}
				if (ref && !in_ranges(&c, sc_vec2pix(SC_MAX_ORDER, v)))
				{
					bad_cov++;
					if (bad_cov < 10) printf("WIDE NOT COVERED: shape %d\n", q % 4);
				}
			}
			sc_cover_free(&c);
			sc_region_free(&r);
		}
		printf("wide polygons: %d built of %d (%d past their vertex mean's hemisphere), %ld points; "
			   "rejected %d, wrong: contains %d, covering %d, area %d\n",
			   built, nwide, fallback, pts, rejected, bad_in, bad_cov, bad_area);
		failures += rejected + bad_in + bad_cov + bad_area + (fallback == 0);
	}

pairs:
	/*
	 * Region against region with composites: sc_region_overlaps() and
	 * sc_region_contains_region() against points.  A point in both regions
	 * means they overlap; a point of a outside b means a is not inside b.
	 * Neither reference can prove the converse (the meeting may be smaller
	 * than any sample), so those are counted, not failed.
	 */
	{
		const char *pname[] = {"", "CONE", "POLYGON", "UNION", "INTERSECTION", "DIFFERENCE", "NOT"};
		int npair = getenv("SC_SELFTEST_NPAIR") ? atoi(getenv("SC_SELFTEST_NPAIR")) : 1200, bad_ov = 0, bad_ct = 0, bad_self = 0, ov_yes = 0, ct_yes = 0,
			ov_unseen = 0, ct_unseen = 0;
		long samples = 0;
		clock_t pair_clock = 0, pair_max = 0;
		int slow_pairs = 0, ct_empty = 0;
		double us;

		for (int q = 0; q < npair; q++)
		{
			double cra = 360 * urand(), cde = asin(2 * urand() - 1) * 180 / M_PI;
			double size = pow(10, -4 + 3.5 * urand());
			sc_region a, b;
			int ov, ct, seen_both = 0, seen_a_not_b = 0, seen_a = 0, seen_b = 0, self_a, self_b;

			nleaf = 0;
			leaf_lite = (q / 2) % 2;
			if (!make_composite(&a, cra, cde, size, 1 + q % 3))
				continue;
			/* b: a leaf or a composite, nearby, from a tenth to ten times the size */
			{
				double s2 = size * pow(10, 2 * urand() - 1), d = size * 1.5 * urand();
				sc_vec3 bc = point_at(sc_radec2vec(cra, cde), d * M_PI / 180, 2 * M_PI * urand());
				double bra, bde;
				int okb;

				vec_radec(bc, &bra, &bde);
				okb = (q % 4 == 0) ? make_leaf(&b, bra, bde, s2) : make_composite(&b, bra, bde, s2, 1 + q % 2);
				if (!okb)
				{
					sc_region_free(&a);
					continue;
				}
			}
			{
				clock_t t1 = clock();

				ov = sc_region_overlaps(&a, &b);
				ct = sc_region_contains_region(&a, &b);
				t1 = clock() - t1;
				pair_clock += t1;
				if (t1 > pair_max)
					pair_max = t1;
				if (t1 * 1000 > CLOCKS_PER_SEC)
					slow_pairs++;	/* over a millisecond */
			}
			ov_yes += ov;
			ct_yes += ct;
			self_a = sc_region_contains_region(&a, &a);
			self_b = sc_region_contains_region(&b, &b);

			for (int l = 0; l < nleaf; l++)
				for (int k = 0; k < 600; k++)
				{
					double rho = (k % 3 ? urand() : 1 / 1.5 * (1 + (urand() - 0.5) * 2e-6)) * leaf_r[l];
					sc_vec3 pt = point_at(leaf_c[l], rho, 2 * M_PI * urand());
					int ia = sc_region_contains(&a, pt), ib = sc_region_contains(&b, pt);

					samples++;
					seen_a |= ia;
					seen_b |= ib;
					if (ia && ib)
						seen_both = 1;
					if (ia && !ib)
						seen_a_not_b = 1;
				}
			/* a region holds itself unless it is empty (then it holds nothing) */
			if ((seen_a && !self_a) || (seen_b && !self_b))
				bad_self++;
			if (ct && !seen_a)
				ct_empty++;
			if (seen_both && !ov)
			{
				bad_ov++;
				if (bad_ov < 10) printf("OVERLAP MISSED %s/%s q=%d size %g\n", pname[a.kind], pname[b.kind], q, size);
			}
			if (seen_a_not_b && ct)
			{
				bad_ct++;
				if (bad_ct < 10) printf("CONTAINS WRONG %s/%s q=%d size %g\n", pname[a.kind], pname[b.kind], q, size);
			}
			if (ov && !seen_both)
				ov_unseen++;
			if (!ct && !seen_a_not_b)
				ct_unseen++;
			sc_region_free(&a);
			sc_region_free(&b);
		}
		leaf_lite = 0;
		us = 1e6 * (double) pair_clock / CLOCKS_PER_SEC / npair;
		printf("composite pairs: %d, %ld points; overlap %d (%d no point seen), contains %d "
			   "(%d not-contained with no point seen, %d contained with no point of a seen); wrong: overlap %d, contains %d, self %d; %.0f us per overlap + contains (slowest %.1f ms, %d over 1 ms)\n",
			   npair, samples, ov_yes, ov_unseen, ct_yes, ct_unseen, ct_empty, bad_ov, bad_ct, bad_self, us,
			   1e3 * (double) pair_max / CLOCKS_PER_SEC, slow_pairs);
		failures += bad_ov + bad_ct + bad_self;
	}

integration:
	/*
	 * AREA and CENTROID of composites (sc_region_measure, as the SQL functions
	 * compute them) against what does not share its code: a cap's area
	 * 2 pi (1 - cos r) and moment c pi sin^2 r, a polygon's exact area, and
	 * inclusion-exclusion, A + B = (A u B) + (A n B), for both.  Each must
	 * hold within the error bounds returned, which are 0 now that
	 * overlapping cones are measured from their boundary; the cells are
	 * tested below.
	 */
	{
		int nint = getenv("SC_SELFTEST_NINT") ? atoi(getenv("SC_SELFTEST_NINT")) : 300,
			bad_area = 0, bad_mom = 0, bad_ann = 0, bad_not = 0, bad_poly = 0, done = 0;
		double worst = 0, worst_bound = 0, worst_mom = 0;
		clock_t t_int = 0;
		long ncalls = 0, ntimed = 0;

		for (int q = 0; q < nint; q++)
		{
			double cra = 360 * urand(), cde = asin(2 * urand() - 1) * 180 / M_PI;
			double ra_ = pow(10, -3 + 3.3 * urand()), rb_ = ra_ * pow(10, urand() - 0.5);
			double sep = (ra_ + rb_) * 1.2 * urand();
			sc_vec3 ca = sc_radec2vec(cra, cde), cb = point_at(ca, sep * M_PI / 180, 2 * M_PI * urand());
			double bra, bde, Aa, Ab, au, ai, eu, ei, ad, ed, an, en;
			sc_vec3 Ma, Mb, mu, mi, md, mn;
			sc_region k[2], u, in, d, nu, nk[2];
			clock_t t1;

			vec_radec(cb, &bra, &bde);
			Aa = 4 * M_PI * pow(sin(ra_ * M_PI / 360), 2);	/* not 1 - cos: it cancels */
			Ab = 4 * M_PI * pow(sin(rb_ * M_PI / 360), 2);
			Ma = sc_scale(ca, M_PI * pow(sin(ra_ * M_PI / 180), 2));
			Mb = sc_scale(cb, M_PI * pow(sin(rb_ * M_PI / 180), 2));

			t1 = clock();
			sc_region_cone(&k[0], cra, cde, ra_, true); sc_region_cone(&k[1], bra, bde, rb_, true);
			sc_region_combine(&u, SC_REGION_UNION, k, 2);
			sc_region_measure(&u, &au, &mu, &eu);
			ntimed++;
			sc_region_cone(&k[0], cra, cde, ra_, true); sc_region_cone(&k[1], bra, bde, rb_, true);
			sc_region_combine(&in, SC_REGION_INTERSECTION, k, 2);
			sc_region_measure(&in, &ai, &mi, &ei);
			ntimed++;
			t_int += clock() - t1;
			ncalls += 2;

			/* inclusion-exclusion, area and moment */
			{
				double dA = fabs(au + ai - Aa - Ab), bound = eu + ei + 1e-15;
				double dM = sc_angle(sc_add(mu, mi), sc_add(Ma, Mb)) ;
				double rel = dA / (Aa + Ab);

				if (dA > bound)
				{
					bad_area++;
					if (bad_area < 10) printf("AREA OUTSIDE ITS BOUND q=%d r=%g,%g: off %g, bound %g\n", q, ra_, rb_, dA, bound);
				}
				if (rel > worst) worst = rel;
				if (bound / (Aa + Ab) > worst_bound) worst_bound = bound / (Aa + Ab);
				/* the moments' directions agree to the bound's share of the area */
				if (dM > 4 * bound / (Aa + Ab) + 1e-9)
				{
					bad_mom++;
					if (bad_mom < 10) printf("MOMENT OFF q=%d r=%g,%g: %g rad\n", q, ra_, rb_, dM);
				}
				if (dM / (fmax(ra_, rb_) * M_PI / 180) > worst_mom) worst_mom = dM / (fmax(ra_, rb_) * M_PI / 180);
			}

			/* an annulus: exact */
			{
				double rin = ra_ * (0.2 + 0.6 * urand());
				double Ain = 4 * M_PI * pow(sin(rin * M_PI / 360), 2);
				sc_vec3 Md;

				sc_region_cone(&k[0], cra, cde, ra_, true); sc_region_cone(&k[1], cra, cde, rin, true);
				sc_region_combine(&d, SC_REGION_DIFFERENCE, k, 2);
				t1 = clock();
				sc_region_measure(&d, &ad, &md, &ed);
				ntimed++;
				t_int += clock() - t1;
				ncalls++;
				Md = sc_scale(ca, M_PI * (pow(sin(ra_ * M_PI / 180), 2) - pow(sin(rin * M_PI / 180), 2)));
				if (fabs(ad - (Aa - Ain)) > ed + 1e-15 || sc_angle(md, Md) > 4 * ed / (Aa - Ain) + 1e-9)
				{
					bad_ann++;
					if (bad_ann < 10) printf("ANNULUS OFF q=%d r=%g in %g: area %g vs %g (bound %g)\n", q, ra_, rin, ad, Aa - Ain, ed);
				}
				sc_region_free(&d);
			}

			/* the rest of the sky: through the complement path */
			{
				sc_region uu;

				sc_region_cone(&k[0], cra, cde, ra_, true); sc_region_cone(&k[1], bra, bde, rb_, true);
				sc_region_combine(&uu, SC_REGION_UNION, k, 2);
				sc_region_combine(&nu, SC_REGION_NOT, &uu, 1);
				sc_region_measure(&nu, &an, &mn, &en);
				ncalls++;
				if (fabs(an - (4 * M_PI - au)) > en + eu + 1e-12 || sc_angle(mn, sc_scale(mu, -1)) > 1e-6)
				{
					bad_not++;
					if (bad_not < 10) printf("NOT OFF q=%d: %g vs %g\n", q, an, 4 * M_PI - au);
				}
				sc_region_free(&nu);
			}

			/* a polygon in a union, against its exact area */
			{
				double pra[4], pde[4], h = ra_ / sqrt(2), cosd = cos(cde * M_PI / 180), Ap, ap, ep, ai2, ei2;
				sc_vec3 mp, mi2;
				sc_region pu, pi;

				if (fabs(cde) < 80)
				{
					pra[0] = cra - h / cosd; pde[0] = cde - h; pra[1] = cra + h / cosd; pde[1] = cde - h;
					pra[2] = cra + h / cosd; pde[2] = cde + h; pra[3] = cra - h / cosd; pde[3] = cde + h;
					if (sc_region_poly(&nk[0], 4, pra, pde, true) == NULL)
					{
						Ap = nk[0].area;
						sc_region_cone(&nk[1], bra, bde, rb_, true);
						sc_region_combine(&pu, SC_REGION_UNION, nk, 2);
						sc_region_measure(&pu, &ap, &mp, &ep);
						sc_region_poly(&nk[0], 4, pra, pde, true);
						sc_region_cone(&nk[1], bra, bde, rb_, true);
						sc_region_combine(&pi, SC_REGION_INTERSECTION, nk, 2);
						sc_region_measure(&pi, &ai2, &mi2, &ei2);
						ncalls += 2;
						if (fabs(ap + ai2 - Ap - Ab) > ep + ei2 + 1e-15)
						{
							bad_poly++;
							if (bad_poly < 10) printf("POLYGON UNION OFF q=%d: %g vs %g\n", q, ap + ai2, Ap + Ab);
						}
						sc_region_free(&pu);
						sc_region_free(&pi);
					}
				}
			}
			sc_region_free(&u);
			sc_region_free(&in);
			done++;
		}
		printf("composite area/centroid: %d cases, worst area error %.2g of the area (bound %.2g), "
			   "worst centroid error %.2g of the size; outside bounds: union/intersection %d, moment %d, "
			   "annulus %d, complement %d, polygon %d; %.2f ms per integration\n",
			   done, worst, worst_bound, worst_mom, bad_area, bad_mom, bad_ann, bad_not, bad_poly,
			   1e3 * (double) t_int / CLOCKS_PER_SEC / (ntimed > 0 ? ntimed : 1));
		failures += bad_area + bad_mom + bad_ann + bad_not + bad_poly;
	}

	/*
	 * sc_region_measure against brute-force integration of the same composite,
	 * on random composites up to three deep (operands overlapping, nested, or
	 * a hair apart): the two must agree within their bounds together.  Then
	 * the shapes the exact rules are for, each against its exact answer:
	 * rows of detector boxes at gaps of 0.0014 to 10 deg, a field less an
	 * inner mask, an intersection with an operand inside the other, the
	 * moment of disjoint cones, and a far piece beside an overlapping pair.
	 */
	{
		int nmeas = getenv("SC_SELFTEST_NMEAS") ? atoi(getenv("SC_SELFTEST_NMEAS")) : 300,
			bad_rand = 0, bad_exact = 0, nrand = 0, nexact = 0, nint_used = 0, nzero = 0;
		double worst_rand = 0;
		clock_t t_meas = 0, t_brute = 0;

		for (int q = 0; q < nmeas; q++)
		{
			double cra = 360 * urand(), cde = asin(1.9 * urand() - 0.95) * 180 / M_PI;
			double size = pow(10, -3 + 3.5 * urand()), am, ai, em, ei;
			sc_vec3 mm, mi;
			sc_region z;
			clock_t t1;

			if (!make_composite(&z, cra, cde, size, 1 + (int) (3 * urand())))
				continue;
			t1 = clock();
			sc_region_measure(&z, &am, &mm, &em);
			t_meas += clock() - t1;
			t1 = clock();
			sc_region_integrate(&z, &ai, &mi, &ei);
			t_brute += clock() - t1;
			nrand++;
			if (em > 0)
				nint_used++;
			else
				nzero++;
			{
				/* both bounds, and the 1e-4 of the smallest piece to which
				 * overlap and containment are decided */
				double tol = em + ei + 1e-6 * fmax(am, ai) + 1e-15;
				double d = fabs(am - ai);

				if (d > tol)
				{
					bad_rand++;
					if (bad_rand < 10)
						printf("MEASURE OFF q=%d size %g: %.12g vs integrated %.12g (bounds %g + %g)\n",
							   q, size, am, ai, em, ei);
				}
				if (d / tol > worst_rand)
					worst_rand = d / tol;
				if (am > 1e-12 && sqrt(sc_dot(mm, mm)) > 1e-3 * am &&
					sc_angle(mm, mi) > 4 * tol / am + 1e-6)
				{
					bad_rand++;
					if (bad_rand < 10)
						printf("MEASURE MOMENT OFF q=%d: %g rad\n", q, sc_angle(mm, mi));
				}
			}
			sc_region_free(&z);
		}

		/* rows of detector boxes, 0.0178 deg, at the equator: the sum of boxes */
		{
			double gaps[] = {0.0014, 0.2, 2.0, 10.0};
			int ns[] = {2, 8, 16};

			for (int gi = 0; gi < 4; gi++)
				for (int ni = 0; ni < 3; ni++)
				{
					int n = ns[ni];
					sc_region *k = malloc(sizeof(sc_region) * n), u;
					double want = 0, a, e;
					sc_vec3 m, wm = {0, 0, 0};

					for (int i = 0; i < n; i++)
					{
						double x = 100 + i * (0.0178 + gaps[gi]), h = 0.0089;
						double pra[4] = {x - h, x + h, x + h, x - h}, pde[4] = {-h, -h, h, h};

						if (sc_region_poly(&k[i], 4, pra, pde, true) != NULL)
							abort();
						want += k[i].area;
						wm = sc_add(wm, sc_scale(sc_region_centroid(&k[i]), k[i].area));
					}
					sc_region_combine(&u, SC_REGION_UNION, k, n);
					sc_region_measure(&u, &a, &m, &e);
					nexact++;
					if (e != 0 || fabs(a - want) > 1e-12 * want || sc_angle(m, wm) > 1e-9)
					{
						bad_exact++;
						printf("BOX ROW OFF n=%d gap %g: %.15g vs %.15g (err %g)\n", n, gaps[gi], a, want, e);
					}
					sc_region_free(&u);
					free(k);
				}
		}

		/* a field less an inner mask; an intersection with an operand inside */
		{
			double masks[] = {0.0005, 0.004, 0.02};

			for (int mi_ = 0; mi_ < 3; mi_++)
				for (int op = 0; op < 2; op++)
				{
					double h = 0.025, pra[4] = {150 - h, 150 + h, 150 + h, 150 - h},
						pde[4] = {2.2 - h, 2.2 - h, 2.2 + h, 2.2 + h}, a, e, want;
					sc_region k[2], z;
					sc_vec3 m;

					sc_region_poly(&k[0], 4, pra, pde, true);
					sc_region_cone(&k[1], 150, 2.2, masks[mi_], true);
					want = op == 0 ? k[0].area - k[1].area : k[1].area;
					sc_region_combine(&z, op == 0 ? SC_REGION_DIFFERENCE : SC_REGION_INTERSECTION, k, 2);
					sc_region_measure(&z, &a, &m, &e);
					nexact++;
					if (e != 0 || fabs(a - want) > 1e-12 * want)
					{
						bad_exact++;
						printf("%s OFF mask %g: %.15g vs %.15g (err %g)\n",
							   op == 0 ? "MASKED FIELD" : "NESTED INTERSECTION", masks[mi_], a, want, e);
					}
					sc_region_free(&z);
				}
		}

		/* disjoint cones: area and moment in closed form */
		for (int q = 0; q < 50; q++)
		{
			double r1 = pow(10, -3 + 3 * urand()), r2 = pow(10, -3 + 3 * urand()), a, e;
			sc_vec3 c1 = sc_radec2vec(360 * urand(), asin(2 * urand() - 1) * 180 / M_PI),
				c2 = point_at(c1, (r1 + r2) * (1.01 + 20 * urand()) * M_PI / 180, 2 * M_PI * urand()), m, want_m;
			double ra2, de2, want;
			sc_region k[2], u;

			vec_radec(c2, &ra2, &de2);
			{
				double ra1, de1;

				vec_radec(c1, &ra1, &de1);
				sc_region_cone(&k[0], ra1, de1, r1, true);
			}
			sc_region_cone(&k[1], ra2, de2, r2, true);
			want = k[0].area + k[1].area;
			want_m = sc_add(sc_scale(k[0].center, M_PI * pow(sin(r1 * M_PI / 180), 2)),
							sc_scale(k[1].center, M_PI * pow(sin(r2 * M_PI / 180), 2)));
			sc_region_combine(&u, SC_REGION_UNION, k, 2);
			sc_region_measure(&u, &a, &m, &e);
			nexact++;
			if (e != 0 || fabs(a - want) > 1e-12 * want ||
				sqrt(sc_dot(sc_add(m, sc_scale(want_m, -1)), sc_add(m, sc_scale(want_m, -1)))) > 1e-12 * want)
			{
				bad_exact++;
				printf("DISJOINT CONES OFF q=%d: %.15g vs %.15g (err %g)\n", q, a, want, e);
			}
			sc_region_free(&u);
		}

		/* a far piece beside an overlapping pair: the pair's lens plus the piece */
		for (int q = 0; q < 20; q++)
		{
			double r = pow(10, -2 + 1.5 * urand()), cra = 360 * urand(), cde = 60 * urand() - 30;
			double a3, e3, a2, e2, far = 3 + 20 * urand();
			sc_region k3[3], k2[2], u3, u2;
			sc_vec3 m3, m2;

			sc_region_cone(&k3[0], cra, cde, r, true);
			sc_region_cone(&k3[1], cra + 0.8 * r, cde, r, true);
			sc_region_cone(&k3[2], cra, cde + far, r / 2, true);
			sc_region_cone(&k2[0], cra, cde, r, true);
			sc_region_cone(&k2[1], cra + 0.8 * r, cde, r, true);
			{
				double want_far = k3[2].area;

				sc_region_combine(&u3, SC_REGION_UNION, k3, 3);
				sc_region_combine(&u2, SC_REGION_UNION, k2, 2);
				sc_region_measure(&u3, &a3, &m3, &e3);
				sc_region_measure(&u2, &a2, &m2, &e2);
				nexact++;
				if (e2 != 0 || e3 != 0 || fabs(a3 - (a2 + want_far)) > 1e-10 * a3 ||
					fabs(a2 - (k2[0].area + k2[1].area - cap_lens(r * M_PI / 180, r * M_PI / 180,
								sc_angle(k2[0].center, k2[1].center)))) > 1e-9 * a2)
				{
					bad_exact++;
					printf("FAR PIECE OFF q=%d: %.15g vs %.15g + %.15g (err %g, %g)\n", q, a3, a2, want_far, e3, e2);
				}
			}
			sc_region_free(&u3);
			sc_region_free(&u2);
		}

		printf("composite measure: %d random composites (%d exact, %d with a part integrated), largest gap "
			   "to brute-force integration %.2g of the two bounds, %.3f ms against %.3f ms per region; "
			   "%d exact cases; off: random %d, exact %d\n",
			   nrand, nzero, nint_used, worst_rand,
			   1e3 * (double) t_meas / CLOCKS_PER_SEC / (nrand > 0 ? nrand : 1),
			   1e3 * (double) t_brute / CLOCKS_PER_SEC / (nrand > 0 ? nrand : 1),
			   nexact, bad_rand, bad_exact);
		failures += bad_rand + bad_exact;
	}

	/*
	 * Overlaps measured from the boundary, against references that share no
	 * code with it: convex polygons clipped by one another (Sutherland-Hodgman
	 * in long double) and the spherical lens of two caps in closed form.  The
	 * polygons are boxes with corners on a coarse lattice, so that edges run
	 * along one another, vertices sit on other boxes' edges and corners
	 * coincide, as tiles and masks do; the cones include tangent pairs.  Then
	 * a tiling with shared edges, and the reported cases.
	 */
	{
		int nbox = getenv("SC_SELFTEST_NBOX") ? atoi(getenv("SC_SELFTEST_NBOX")) : 2000,
			bad = 0, nmeas_ = 0, nint_ = 0;
		double worst_box = 0, worst_cone = 0, worst_us = 0, worst_int = 0;

		for (int q = 0; q < nbox; q++)
		{
			double sizes[] = {0.01, 0.1, 1.0}, decs[] = {0, 35, -60};
			double s = sizes[q % 3], d0 = decs[(q / 3) % 3] + (q % 2 ? 0.37 * s : 0), r0 = 360 * urand();
			sc_region b[3], z;
			double bra[3][4], bde[3][4];
			lpoly lb[3];
			double A[3], I[3][3], I3, want, got, e, us;
			sc_vec3 m;

			for (int i = 0; i < 3; i++)
			{
				int x0 = (int) (4 * urand()), x1 = x0 + 1 + (int) ((4 - x0) * urand()),
					y0 = (int) (4 * urand()), y1 = y0 + 1 + (int) ((4 - y0) * urand());
				double *pra = bra[i], *pde = bde[i], k = s / 4 / cos(d0 * M_PI / 180);

				pra[0] = r0 + x0 * k; pde[0] = d0 + y0 * s / 4;
				pra[1] = r0 + x1 * k; pde[1] = d0 + y0 * s / 4;
				pra[2] = r0 + x1 * k; pde[2] = d0 + y1 * s / 4;
				pra[3] = r0 + x0 * k; pde[3] = d0 + y1 * s / 4;
				if (sc_region_poly(&b[i], 4, pra, pde, true) != NULL)
					abort();
				lb[i] = lpoly_of(&b[i]);
				A[i] = lpoly_area(&lb[i]);
			}
			for (int i = 0; i < 3; i++)
				for (int j = 0; j < 3; j++)
					I[i][j] = lpoly_area_clipped(lb[i], &b[j], NULL);
			I3 = lpoly_area_clipped(lb[0], &b[1], &b[2]);

			for (int op = 0; op < 5; op++)
			{
				sc_region k3[3], nb;

				for (int i = 0; i < 3; i++)
					sc_region_poly(&k3[i], 4, bra[i], bde[i], true);
				switch (op)
				{
					case 0:
						sc_region_combine(&z, SC_REGION_UNION, k3, 2);
						want = A[0] + A[1] - I[0][1];
						sc_region_free(&k3[2]);
						break;
					case 1:
						sc_region_combine(&z, SC_REGION_INTERSECTION, k3, 2);
						want = I[0][1];
						sc_region_free(&k3[2]);
						break;
					case 2:
						sc_region_combine(&z, SC_REGION_DIFFERENCE, k3, 2);
						want = A[0] - I[0][1];
						sc_region_free(&k3[2]);
						break;
					case 3:
						sc_region_combine(&z, SC_REGION_UNION, k3, 3);
						want = A[0] + A[1] + A[2] - I[0][1] - I[0][2] - I[1][2] + I3;
						break;
					default:
						/* A and not B, and C: a NOT inside, three pieces */
						sc_region_combine(&nb, SC_REGION_NOT, &k3[1], 1);
						k3[1] = nb;
						sc_region_combine(&z, SC_REGION_INTERSECTION, k3, 3);
						want = I[0][2] - I3;
						break;
				}
				{
					clock_t t1 = clock();

					for (int rep = 0; rep < 10; rep++)
						sc_region_measure(&z, &got, &m, &e);
					us = 1e6 * (double) (clock() - t1) / CLOCKS_PER_SEC / 10;
				}
				nmeas_++;
				if (us > worst_us)
					worst_us = us;
				{
					double rel = fabs(got - want) / fmax(A[0], fmax(A[1], A[2]));

					if (rel > worst_box)
						worst_box = rel;
					/* edges within 1e-10 rad of a line are taken as on it */
					if (rel > 1e-7 || e != 0)
					{
						bad++;
						if (bad < 10 || (getenv("SC_VERBOSE") && rel > 1e-6))
							printf("LATTICE BOXES OFF q=%d op %d size %g dec %g: %.15g vs %.15g (%.2g, err %g)\n",
								   q, op, s, d0, got, want, rel, e);
					}
				}
				/*
				 * The cells, what a composite with a MOC still gets: within the
				 * bound returned, and where the overlap is compact within 2e-4,
				 * box edges along RA and Dec included (not slivers, whose bound
				 * is their area or more).
				 */
				if (op < 2 && q % 4 == 0 && I[0][1] > 0 && want > 1e-3 * fmax(A[0], A[1]))
				{
					double ai, ei;
					sc_vec3 mi;

					sc_region_integrate(&z, &ai, &mi, &ei);
					nint_++;
					/* within its bound always; within 2e-4 where it is compact */
					int compact = want > 0.25 * fmax(A[0], A[1]);

					if (compact && fabs(ai - want) / want > worst_int)
						worst_int = fabs(ai - want) / want;
					if ((compact && fabs(ai - want) > 2e-4 * want) || fabs(ai - want) > ei)
					{
						bad++;
						if (bad < 10)
							printf("LATTICE BOXES INTEGRATED OFF q=%d op %d size %g dec %g: %.15g vs %.15g (bound %g)\n",
								   q, op, s, d0, ai, want, ei);
					}
				}
				sc_region_free(&z);
			}
			for (int i = 0; i < 3; i++)
				sc_region_free(&b[i]);
		}

		/* cone pairs, tangent ones among them, against the lens */
		for (int q = 0; q < 1000; q++)
		{
			double r1 = pow(10, -4 + 4.2 * urand()) * M_PI / 180, r2 = r1 * pow(10, urand() - 0.5),
				d = (q % 4 == 0) ? r1 + r2 : (q % 4 == 1) ? fabs(r1 - r2) : (r1 + r2) * 1.02 * urand();
			double ra1 = 360 * urand(), de1 = 160 * urand() - 80, ra2, de2, A1, A2, L, au, ai, e, rel;
			sc_vec3 c1 = sc_radec2vec(ra1, de1), c2 = point_at(c1, d, 2 * M_PI * urand()), mu, mi, M;
			sc_region k[2], z;
			clock_t t1;

			if (r2 > 1.4)
				continue;
			vec_radec(c2, &ra2, &de2);
			c2 = sc_radec2vec(ra2, de2);
			d = sc_angle(c1, c2);
			A1 = 4 * M_PI * pow(sin(r1 / 2), 2);
			A2 = 4 * M_PI * pow(sin(r2 / 2), 2);
			L = cap_lens(r1, r2, d);
			t1 = clock();
			sc_region_cone(&k[0], ra1, de1, r1 * 180 / M_PI, true);
			sc_region_cone(&k[1], ra2, de2, r2 * 180 / M_PI, true);
			sc_region_combine(&z, SC_REGION_UNION, k, 2);
			sc_region_measure(&z, &au, &mu, &e);
			sc_region_free(&z);
			sc_region_cone(&k[0], ra1, de1, r1 * 180 / M_PI, true);
			sc_region_cone(&k[1], ra2, de2, r2 * 180 / M_PI, true);
			sc_region_combine(&z, SC_REGION_INTERSECTION, k, 2);
			sc_region_measure(&z, &ai, &mi, &e);
			sc_region_free(&z);
			if (1e6 * (double) (clock() - t1) / CLOCKS_PER_SEC / 2 > worst_us)
				worst_us = 1e6 * (double) (clock() - t1) / CLOCKS_PER_SEC / 2;
			nmeas_ += 2;
			/* tangent pairs: the lens is 0 or the smaller cap, to the tolerances */
			rel = fmax(fabs(au - (A1 + A2 - L)), fabs(ai - L)) / fmax(A1, A2);
			M = sc_add(sc_add(sc_scale(c1, M_PI * pow(sin(r1), 2)), sc_scale(c2, M_PI * pow(sin(r2), 2))),
					   sc_scale(sc_add(mu, mi), -1));
			if (rel > worst_cone)
				worst_cone = rel;
			if (rel > (q % 4 < 2 ? 1e-8 : 1e-9) || sqrt(sc_dot(M, M)) > 1e-9 * (A1 + A2))
			{
				bad++;
				if (bad < 10 || (getenv("SC_VERBOSE") && rel > 1e-6))
					printf("CONE PAIR OFF q=%d r %g %g d %g: union %.15g vs %.15g, intersection %.15g vs %.15g\n",
						   q, r1, r2, d, au, A1 + A2 - L, ai, L);
			}
		}

		/* a tiling with shared edges and corners: the tiles' sum, a hole, a row */
		for (int q = 0; q < 6; q++)
		{
			double s = (q % 3 == 0) ? 0.01 : (q % 3 == 1) ? 0.1 : 1, d0 = q < 3 ? -0.5 * s : 40, r0 = 360 * urand();
			int nx = 4, ny = 3;
			sc_region t[12], all, z, kids[2];
			double sum = 0, a, e, tra[12][4], tde[12][4];
			sc_vec3 m;

			for (int j = 0; j < ny; j++)
				for (int i = 0; i < nx; i++)
				{
					double k = s / cos(d0 * M_PI / 180), *pra = tra[j * nx + i], *pde = tde[j * nx + i];

					pra[0] = r0 + i * k; pra[1] = r0 + (i + 1) * k; pra[2] = pra[1]; pra[3] = pra[0];
					pde[0] = d0 + j * s; pde[1] = pde[0]; pde[2] = d0 + (j + 1) * s; pde[3] = pde[2];
					sc_region_poly(&t[j * nx + i], 4, pra, pde, true);
					sum += t[j * nx + i].area;
				}
			{
				double a5 = t[5].area;

				sc_region_combine(&all, SC_REGION_UNION, t, nx * ny);
				sc_region_measure(&all, &a, &m, &e);
				nmeas_++;
				if (fabs(a - sum) > 1e-9 * sum || e != 0)
				{
					bad++;
					printf("TILING OFF size %g: %.15g vs %.15g (err %g)\n", s, a, sum, e);
				}
				/* the tiling less an inner tile: a hole flush with four tiles */
				kids[0] = all;
				sc_region_poly(&kids[1], 4, tra[5], tde[5], true);
				sc_region_combine(&z, SC_REGION_DIFFERENCE, kids, 2);
				sc_region_measure(&z, &a, &m, &e);
				nmeas_++;
				if (fabs(a - (sum - a5)) > 1e-9 * sum || e != 0)
				{
					bad++;
					printf("TILING LESS A TILE OFF size %g: %.15g vs %.15g (err %g)\n", s, a, sum - a5, e);
				}
				sc_region_free(&z);
			}
		}

		printf("overlaps from the boundary: %d measures; lattice boxes worst %.2g, cone pairs worst %.2g of the "
			   "larger piece; slowest %.0f us; %d of them integrated over cells instead, all within their bounds: "
			   "worst %.2g of the area where compact; "
			   "off %d\n", nmeas_, worst_box, worst_cone, worst_us, nint_, worst_int, bad);
		failures += bad;
	}

	printf("%s (%d false negatives)\n", failures ? "FAILED" : "ALL OK", failures);
	return failures ? 1 : 0;
}
