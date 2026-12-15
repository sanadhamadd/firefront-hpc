#include "sim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _OPENMP
#include <omp.h>
#endif

#include "decomp.h"
#include "halo.h"
#include "landscape.h"
#include "rng.h"
#include "rules.h"
#include "timers.h"
#include "update.h"

struct Sim {
    Params p;              /* p.nx, p.ny are the size of the whole (global) grid */
    Rules rules;
    Decomp d;              /* this rank's block: d.nx x d.ny cells starting at d.x0, d.y0 */
    Halo halo;             /* how the border is filled from the neighbouring ranks */
    int stride;            /* d.nx + 2, the grids have a border of one cell */
    int step;              /* steps done so far */
    double t_halo;         /* seconds in the halo exchange since the last sim_reset_times */
    double t_compute;      /* seconds updating cells since the last sim_reset_times */
    double t_post, t_wait, t_interior, t_boundary;
    uint8_t *old_state;
    uint8_t *new_state;
    float *fuel;
    float *elev;

    /* The four grids above point into these buffers. Each buffer holds the global rows
       win_base .. win_base + win_rows - 1 (border rows included). Normally that is exactly
       this rank's block. With --rebalance it is a wider window, so that when the strip
       boundaries move, the rows a rank keeps stay where they are in memory. */
    uint8_t *buf_old, *buf_new;
    float *buf_fuel, *buf_elev;
    int win_base, win_rows;

    /* Tile skipping (--skip-tiles T, experiment E8). The own cells are cut into tiles of
       T x T cells. A tile with no burning cell in it or next to it cannot change, so its
       update is skipped. See update_tiles. */
    int tiles_x, tiles_y;      /* tiles across and down this rank's block */
    int tiles_ready;           /* 1 = tile_burning describes old_state */
    int *tile_burning;         /* burning cells per tile in old_state */
    int *tile_burning_next;    /* the same for new_state, counted during the step */
    uint8_t *tile_same;        /* 1 = old_state and new_state hold the same cells on this tile */
    uint8_t *tile_updated;     /* 1 = some cell of the tile was computed in this step */
    long long tiles_updated;   /* tiles computed since the last sim_reset_times */
    long long tiles_total;     /* tiles looked at since the last sim_reset_times */

    /* Load balancing (--rebalance K, MPI with strips). row_work[r] adds up the work on
       own row r since the last rebalance; see tiles_finish and rebalance. */
    double *row_work;
    long long rebalances;      /* times the boundaries moved since the last sim_reset_times */
    long long rows_moved;      /* rows that changed rank, summed over those times */
    double t_rebalance;        /* seconds spent deciding and moving, since the last reset */
};

/* global index of local cell (r, c), r and c counted from the border (1 = first own cell) */
static uint64_t global_cell(const Sim *s, int r, int c)
{
    return (uint64_t)(s->d.y0 + r - 1) * (uint64_t)s->p.nx + (uint64_t)(s->d.x0 + c - 1);
}

/* add a value over all ranks (nothing to do without MPI) */
static long long sum_ranks(const Sim *s, long long local)
{
#ifdef USE_MPI
    long long total;
    MPI_Allreduce(&local, &total, 1, MPI_LONG_LONG, MPI_SUM, s->d.comm);
    return total;
#else
    (void)s;
    return local;
#endif
}

/*
 * Set a 3 x 3 patch to burning; x, y is its top left cell (global, 0-based).
 * Only the cells inside this rank's block are set, so a patch on a rank border
 * ends up split over the ranks that own its cells.
 */
static void ignite_patch(Sim *s, int ix, int iy)
{
    for (int dy = 0; dy < 3; dy++) {
        for (int dx = 0; dx < 3; dx++) {
            int x = ix + dx, y = iy + dy;
            if (x >= s->p.nx || y >= s->p.ny)
                continue;
            int lx = x - s->d.x0, ly = y - s->d.y0;
            if (lx >= 0 && lx < s->d.nx && ly >= 0 && ly < s->d.ny)
                s->old_state[(ly + 1) * s->stride + (lx + 1)] = 1;
        }
    }
}

/* allocate the four buffers for rows rows (zeroed: border cells outside the grid stay 0) */
static int window_alloc(Sim *s, int rows)
{
    size_t n = (size_t)s->stride * (size_t)rows;
    s->buf_old = calloc(n, 1);
    s->buf_new = calloc(n, 1);
    s->buf_fuel = calloc(n, sizeof(float));
    s->buf_elev = calloc(n, sizeof(float));
    return (!s->buf_old || !s->buf_new || !s->buf_fuel || !s->buf_elev);
}

/* point the grids at this rank's block inside the window (row 0 = the border row above) */
static void point_into_window(Sim *s)
{
    size_t off = (size_t)(s->d.y0 - 1 - s->win_base) * (size_t)s->stride;
    s->old_state = s->buf_old + off;
    s->new_state = s->buf_new + off;
    s->fuel = s->buf_fuel + off;
    s->elev = s->buf_elev + off;
}

#ifdef USE_MPI
/* a window for the global rows a .. b - 1 plus one average strip of room on each side */
static void window_around(const Sim *s, int a, int b, int *base, int *rows)
{
    int room = (s->p.ny + s->d.size - 1) / s->d.size;
    int first = a - 1 - room, last = b + room;
    if (first < -1) first = -1;
    if (last > s->p.ny) last = s->p.ny;
    *base = first;
    *rows = last - first + 1;
}
#endif

Sim *sim_create(const Params *p)
{
    Sim *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->p = *p;
    if (decomp_init(&s->d, p->nx, p->ny, p->decomp) != 0) {
        free(s);
        return NULL;
    }
    s->stride = s->d.nx + 2;
    s->step = 0;
    rules_build(&s->rules, p);
    halo_init(&s->halo, &s->d);

    s->win_base = s->d.y0 - 1;
    s->win_rows = s->d.ny + 2;
#ifdef USE_MPI
    if (p->rebalance > 0)
        window_around(s, s->d.y0, s->d.y0 + s->d.ny, &s->win_base, &s->win_rows);
#endif
    if (window_alloc(s, s->win_rows) != 0) {
        sim_free(s);
        return NULL;
    }
    point_into_window(s);
    if (p->skip_tiles > 0) {
        int t = p->skip_tiles;
        s->tiles_x = (s->d.nx + t - 1) / t;
        s->tiles_y = (s->d.ny + t - 1) / t;
        size_t tiles = (size_t)s->tiles_x * (size_t)s->tiles_y;
        s->tile_burning = calloc(tiles, sizeof(int));
        s->tile_burning_next = calloc(tiles, sizeof(int));
        s->tile_same = calloc(tiles, 1);
        s->tile_updated = calloc(tiles, 1);
        if (!s->tile_burning || !s->tile_burning_next || !s->tile_same || !s->tile_updated) {
            sim_free(s);
            return NULL;
        }
    }
    if (p->rebalance > 0) {
        s->row_work = calloc((size_t)s->d.ny + 2, sizeof(double));
        if (!s->row_work) {
            sim_free(s);
            return NULL;
        }
    }

    landscape_fill(s->fuel, s->elev, s->d.nx, s->d.ny, s->d.x0, s->d.y0, p);

    if (p->ignitions == 1) {
        /* one fire start, at the default place or at --ignite */
        int ix = (p->ignite_x >= 0) ? p->ignite_x : p->nx / 6;
        int iy = (p->ignite_y >= 0) ? p->ignite_y : p->ny / 2;
        ignite_patch(s, ix, iy);
    } else {
        int x, y;
        for (int k = 0; k < p->ignitions; k++) {
            sim_ignition_place(p, k, &x, &y);
            ignite_patch(s, x, y);
        }
    }
    return s;
}

void sim_free(Sim *s)
{
    if (!s) return;
    free(s->buf_old);
    free(s->buf_new);
    free(s->buf_fuel);
    free(s->buf_elev);
    free(s->tile_burning);
    free(s->tile_burning_next);
    free(s->tile_same);
    free(s->tile_updated);
    free(s->row_work);
    halo_free(&s->halo);
    decomp_free(&s->d);
    free(s);
}

/* 1 if old_state has a burning cell in rows r0..r1, columns c0..c1 (local, may include
   the border). Own cells are looked up per tile, which may say yes too often but never
   too rarely; border cells (the halo from the neighbouring ranks) are read one by one. */
static int burning_in(const Sim *s, int r0, int r1, int c0, int c1)
{
    const int T = s->p.skip_tiles, B = s->rules.burn_steps, stride = s->stride;
    const int nx = s->d.nx, ny = s->d.ny;
    const uint8_t *old = s->old_state;

    int a = r0 < 1 ? 1 : r0, b = r1 > ny ? ny : r1;
    int c = c0 < 1 ? 1 : c0, d = c1 > nx ? nx : c1;
    for (int tr = (a - 1) / T; tr <= (b - 1) / T; tr++)
        for (int tc = (c - 1) / T; tc <= (d - 1) / T; tc++)
            if (s->tile_burning[tr * s->tiles_x + tc] > 0)
                return 1;

    if (r0 == 0 || r1 == ny + 1) {
        for (int k = c0; k <= c1; k++)
            if ((r0 == 0 && is_burning(old[k], B)) ||
                (r1 == ny + 1 && is_burning(old[(ny + 1) * stride + k], B)))
                return 1;
    }
    if (c0 == 0 || c1 == nx + 1) {
        for (int k = r0; k <= r1; k++)
            if ((c0 == 0 && is_burning(old[k * stride], B)) ||
                (c1 == nx + 1 && is_burning(old[k * stride + nx + 1], B)))
                return 1;
    }
    return 0;
}

/*
 * update_block with --skip-tiles. A cell whose 3 x 3 neighbourhood has no burning cell
 * keeps its state and draws no random number, so a tile part with no burning cell in it
 * or on its one-cell rim gets new_state = old_state, and the result is bit for bit the
 * same as without skipping. Such a part is copied from old_state, or not touched at all
 * if both grids already agree on the tile (it was not computed in the previous step
 * either). Tiles are handed out dynamically, because only the ones near the fire cost
 * much, in chunks of up to 64: one tile at a time made 8 threads slower than one thread
 * on 8192^2 (most tiles are skipped, so handing them out cost more than the work), and
 * chunks of 64 and 512 were equally fast. With few tiles (large T or small blocks) the
 * chunks get smaller, so that every thread still gets work. Each tile is handled by one
 * thread, so the per-tile counters need no locks.
 */
static void update_tiles(Sim *s, int r0, int r1, int c0, int c1, uint64_t step)
{
    const int T = s->p.skip_tiles, B = s->rules.burn_steps, stride = s->stride;
    const uint8_t *old = s->old_state;
    uint8_t *new_ = s->new_state;

    int offset[8];
    for (int d = 0; d < 8; d++)
        offset[d] = NB_DR[d] * stride + NB_DC[d];

    const int tr0 = (r0 - 1) / T, tc0 = (c0 - 1) / T;
    const int across = (c1 - 1) / T - tc0 + 1;
    const int count = ((r1 - 1) / T - tr0 + 1) * across;

#ifdef _OPENMP
    /* chunks of up to 64 tiles, but at least about 8 chunks per thread when there are few tiles */
    int chunk = count / (8 * omp_get_max_threads());
    if (chunk > 64) chunk = 64;
    if (chunk < 1) chunk = 1;
#pragma omp parallel for schedule(dynamic, chunk)
#endif
    for (int k = 0; k < count; k++) {
        int tr = tr0 + k / across, tc = tc0 + k % across;
        int t = tr * s->tiles_x + tc;
        int a = tr * T + 1, b = tr * T + T, c = tc * T + 1, d = tc * T + T;
        if (a < r0) a = r0;
        if (b > r1) b = r1;
        if (c < c0) c = c0;
        if (d > c1) d = c1;

        if (!burning_in(s, a - 1, b + 1, c - 1, d + 1)) {
            if (!s->tile_same[t])
                for (int r = a; r <= b; r++)
                    memcpy(new_ + r * stride + c, old + r * stride + c, (size_t)(d - c + 1));
            continue;
        }

        int burning = 0;
        for (int r = a; r <= b; r++) {
            for (int col = c; col <= d; col++) {
                int i = r * stride + col;
                ff_cell_update(&s->rules, s->fuel, s->elev, old, new_, offset, B, i,
                               s->p.seed, global_cell(s, r, col), step);
                burning += is_burning(new_[i], B);
            }
        }
        s->tile_burning_next[t] += burning;
        s->tile_updated[t] = 1;
    }
}

/*
 * Update the own cells in rows r0..r1 and columns c0..c1 (local, 1 = first own cell)
 * from old_state into new_state. The rows are shared among the OpenMP threads.
 * sim_step calls it once for the whole block; an overlapped version can call it
 * first for the inner cells and, after the halo has arrived, for the boundary ring.
 */
static void update_block(Sim *s, int r0, int r1, int c0, int c1, uint64_t step)
{
    if (r0 > r1 || c0 > c1)
        return;
    if (s->p.skip_tiles > 0) {
        update_tiles(s, r0, r1, c0, c1, step);
        return;
    }

    const int stride = s->stride;
    const int B = s->rules.burn_steps;
    const uint8_t *old = s->old_state;
    uint8_t *new_ = s->new_state;

    int offset[8];
    for (int d = 0; d < 8; d++)
        offset[d] = NB_DR[d] * stride + NB_DC[d];

#ifdef _OPENMP
#pragma omp parallel for schedule(static)
#endif
    for (int r = r0; r <= r1; r++) {
        for (int c = c0; c <= c1; c++) {
            int i = r * stride + c;
            /* ff_cell_update is always_inline: Apple clang was ~13 % slower when this
               rule was an ordinary call (2048^2, 200 steps). */
            ff_cell_update(&s->rules, s->fuel, s->elev, old, new_, offset, B, i,
                           s->p.seed, global_cell(s, r, c), step);
        }
    }
}

/* count the burning cells of every tile in old_state (first step only) */
static void tiles_start(Sim *s)
{
    const int T = s->p.skip_tiles, B = s->rules.burn_steps;
    memset(s->tile_burning, 0, (size_t)s->tiles_x * (size_t)s->tiles_y * sizeof(int));
    for (int r = 1; r <= s->d.ny; r++)
        for (int c = 1; c <= s->d.nx; c++)
            if (is_burning(s->old_state[r * s->stride + c], B))
                s->tile_burning[((r - 1) / T) * s->tiles_x + (c - 1) / T]++;
    s->tiles_ready = 1;
}

/* A skipped tile is counted as 1/50 of a computed one when the work per row is added up
   for --rebalance. Skipping still costs a look at the tile and its rim, and sometimes a
   copy; the exact value only moves the boundaries a little. */
#define SKIPPED_TILE_WORK 0.02

/* after a step, before the grids swap: new_state becomes old_state */
static void tiles_finish(Sim *s)
{
    int tiles = s->tiles_x * s->tiles_y;
    long long updated = 0;
    if (s->row_work) {
        const int T = s->p.skip_tiles;
        for (int tr = 0; tr < s->tiles_y; tr++) {
            double work = 0.0;
            for (int tc = 0; tc < s->tiles_x; tc++)
                work += s->tile_updated[tr * s->tiles_x + tc] ? 1.0 : SKIPPED_TILE_WORK;
            int last = tr * T + T < s->d.ny ? tr * T + T : s->d.ny;
            for (int r = tr * T + 1; r <= last; r++)
                s->row_work[r] += work;
        }
    }
    for (int t = 0; t < tiles; t++) {
        /* a tile that was only copied or skipped is now the same in both grids */
        s->tile_same[t] = !s->tile_updated[t];
        updated += s->tile_updated[t];
        s->tile_updated[t] = 0;
        s->tile_burning[t] = s->tile_burning_next[t];
        s->tile_burning_next[t] = 0;
    }
    s->tiles_updated += updated;
    s->tiles_total += tiles;
}

static double step_seconds(const Sim *s)
{
    return s->p.verify_only ? 0.0 : wall_seconds();
}

#ifdef USE_MPI
static void step_overlap(Sim *s)
{
    const int nx = s->d.nx, ny = s->d.ny;
    const uint64_t step = (uint64_t)s->step;
    const int rows = s->d.py > 1, columns = s->d.px > 1;
    MPI_Request requests[HALO_REQUESTS];

    double start = step_seconds(s);
    if (rows)
        halo_post_rows(&s->d, s->old_state, requests);
    else
        halo_post_columns(&s->halo, &s->d, s->old_state, requests);
    double posted = step_seconds(s);

    /* All reads are from own cells. The send buffer is read-only until completion,
       and the update writes to the other grid. */
    update_block(s, 2, ny - 1, 2, nx - 1, step);
    double interior = step_seconds(s);
    MPI_Waitall(HALO_REQUESTS, requests, MPI_STATUSES_IGNORE);
    double first_wait = step_seconds(s);
    double post_time = posted - start;
    double wait_time = first_wait - interior;
    double ready = first_wait;

    if (rows && columns) {
        /* Column sends read the just-received halo rows to forward the corners. */
        halo_post_columns(&s->halo, &s->d, s->old_state, requests);
        double columns_posted = step_seconds(s);
        MPI_Waitall(HALO_REQUESTS, requests, MPI_STATUSES_IGNORE);
        ready = step_seconds(s);
        post_time += columns_posted - first_wait;
        wait_time += ready - columns_posted;
    }

    if (nx <= 2 || ny <= 2) {
        update_block(s, 1, ny, 1, nx, step);
    } else {
        update_block(s, 1, 1, 1, nx, step);
        update_block(s, ny, ny, 1, nx, step);
        update_block(s, 2, ny - 1, 1, 1, step);
        update_block(s, 2, ny - 1, nx, nx, step);
    }
    double end = step_seconds(s);
    s->t_post += post_time;
    s->t_wait += wait_time;
    s->t_halo += post_time + wait_time;
    s->t_interior += interior - posted;
    s->t_boundary += end - ready;
    s->t_compute += (interior - posted) + (end - ready);
}
#endif

#ifdef USE_MPI
/* Rebalance only if the busiest rank has at least this much more work than the average. */
#define REBALANCE_MIN_GAIN 1.05

/*
 * Cut ny rows with work w[0..ny-1] into parts strips of about equal work. Every strip
 * gets at least one row. Writes the number of rows of each strip into rows[].
 */
static void cut_rows(const double *w, int ny, int parts, int *rows)
{
    double total = 0.0;
    for (int y = 0; y < ny; y++)
        total += w[y];
    int y = 0;
    double done = 0.0;
    for (int k = 0; k < parts; k++) {
        int start = y;
        int must_leave = parts - 1 - k;          /* one row for every later strip */
        if (k == parts - 1) {
            y = ny;
        } else {
            double target = total * (double)(k + 1) / (double)parts;
            y++;                                 /* at least one row */
            done += w[start];
            while (y < ny - must_leave && done + 0.5 * w[y] < target) {
                done += w[y];
                y++;
            }
        }
        rows[k] = y - start;
    }
}

/*
 * --rebalance K: move the strip boundaries so that every rank gets about the same work.
 * The work per row is what tiles_finish added up since the last call: tiles that were
 * computed count 1, skipped tiles SKIPPED_TILE_WORK. Rank 0 cuts the rows, then every rank
 * sends the rows it no longer owns to their new owner (MPI_Alltoallv), with their fuel
 * and elevation. The tile counts are rebuilt in the next step, and the random numbers
 * depend only on the global cell, so the result stays bit for bit the same.
 */
static void rebalance(Sim *s)
{
    Decomp *d = &s->d;
    const int P = d->size, me = d->rank, nx = d->nx, gny = s->p.ny, stride = s->stride;

    int *old_rows = malloc(sizeof(int) * P), *old_y0 = malloc(sizeof(int) * P);
    int *new_rows = malloc(sizeof(int) * P), *new_y0 = malloc(sizeof(int) * P);
    int *scount = malloc(sizeof(int) * P), *sdispl = malloc(sizeof(int) * P);
    int *rcount = malloc(sizeof(int) * P), *rdispl = malloc(sizeof(int) * P);
    double *all_work = (me == 0) ? malloc(sizeof(double) * (size_t)gny) : NULL;
    if (!old_rows || !old_y0 || !new_rows || !new_y0 || !scount || !sdispl || !rcount || !rdispl
        || (me == 0 && !all_work))
        MPI_Abort(d->comm, 1);

    MPI_Allgather(&d->ny, 1, MPI_INT, old_rows, 1, MPI_INT, d->comm);
    /* The clock starts after this first collective: waiting here for the slowest rank
       is the imbalance itself, not a cost of rebalancing. */
    double t0 = step_seconds(s);
    for (int k = 0, y = 0; k < P; k++) {
        old_y0[k] = y;
        y += old_rows[k];
    }
    MPI_Gatherv(s->row_work + 1, d->ny, MPI_DOUBLE, all_work, old_rows, old_y0, MPI_DOUBLE,
                0, d->comm);
    memset(s->row_work, 0, sizeof(double) * ((size_t)d->ny + 2));

    int move = 0;
    if (me == 0) {
        double total = 0.0, busiest = 0.0;
        for (int k = 0; k < P; k++) {
            double w = 0.0;
            for (int y = old_y0[k]; y < old_y0[k] + old_rows[k]; y++)
                w += all_work[y];
            total += w;
            if (w > busiest) busiest = w;
        }
        if (total > 0.0 && busiest > REBALANCE_MIN_GAIN * total / P) {
            cut_rows(all_work, gny, P, new_rows);
            for (int k = 0; k < P; k++)
                if (new_rows[k] != old_rows[k]) move = 1;
        }
    }
    MPI_Bcast(&move, 1, MPI_INT, 0, d->comm);
    if (move) {
        MPI_Bcast(new_rows, P, MPI_INT, 0, d->comm);
        for (int k = 0, y = 0; k < P; k++) {
            new_y0[k] = y;
            y += new_rows[k];
        }

        /* A row travels as its state (nx bytes) followed by its fuel and elevation
           (stride floats each, border columns included), so nothing has to be generated
           again. Rows this rank keeps are copied directly, not sent to itself. */
        const int my_a = old_y0[me], my_b = my_a + old_rows[me];
        const int new_a = new_y0[me], new_b = new_a + new_rows[me];
        const size_t row_bytes = (size_t)nx + 2 * sizeof(float) * (size_t)stride;
        int send_rows = 0, recv_rows = 0;
        for (int j = 0; j < P; j++) {
            int a = my_a > new_y0[j] ? my_a : new_y0[j];
            int b = my_b < new_y0[j] + new_rows[j] ? my_b : new_y0[j] + new_rows[j];
            scount[j] = (j != me && b > a) ? b - a : 0;
            a = new_a > old_y0[j] ? new_a : old_y0[j];
            b = new_b < old_y0[j] + old_rows[j] ? new_b : old_y0[j] + old_rows[j];
            rcount[j] = (j != me && b > a) ? b - a : 0;
            send_rows += scount[j];
            recv_rows += rcount[j];
        }
        MPI_Datatype row_type;
        MPI_Type_contiguous((int)row_bytes, MPI_UNSIGNED_CHAR, &row_type);
        MPI_Type_commit(&row_type);
        uint8_t *send = malloc((size_t)(send_rows > 0 ? send_rows : 1) * row_bytes);
        uint8_t *recv = malloc((size_t)(recv_rows > 0 ? recv_rows : 1) * row_bytes);
        if (!send || !recv)
            MPI_Abort(d->comm, 1);
        for (int j = 0, at = 0; j < P; j++) {
            sdispl[j] = at;
            if (scount[j] == 0) continue;
            int a = my_a > new_y0[j] ? my_a : new_y0[j];
            for (int g = a; g < a + scount[j]; g++, at++) {
                uint8_t *row = send + (size_t)at * row_bytes;
                size_t local = (size_t)(g - my_a + 1) * stride;
                memcpy(row, s->old_state + local + 1, (size_t)nx);
                memcpy(row + nx, s->fuel + local, sizeof(float) * (size_t)stride);
                memcpy(row + nx + sizeof(float) * (size_t)stride, s->elev + local,
                       sizeof(float) * (size_t)stride);
            }
        }
        for (int j = 0, at = 0; j < P; j++) {
            rdispl[j] = at;
            at += rcount[j];
        }
        MPI_Alltoallv(send, scount, sdispl, row_type, recv, rcount, rdispl, row_type, d->comm);
        MPI_Type_free(&row_type);

        /* If the new block with its border rows does not fit into the window, move to a
           new window around it and copy the rows this rank keeps; otherwise they stay. */
        if (new_a - 1 < s->win_base || new_b > s->win_base + s->win_rows - 1) {
            uint8_t *old_buf = s->buf_old, *new_buf = s->buf_new;
            float *fuel_buf = s->buf_fuel, *elev_buf = s->buf_elev;
            int base = s->win_base;
            window_around(s, new_a, new_b, &s->win_base, &s->win_rows);
            if (window_alloc(s, s->win_rows) != 0)
                MPI_Abort(d->comm, 1);
            int keep_a = my_a > new_a ? my_a : new_a, keep_b = my_b < new_b ? my_b : new_b;
            for (int g = keep_a; g < keep_b; g++) {
                size_t from = (size_t)(g - base) * stride, to = (size_t)(g - s->win_base) * stride;
                memcpy(s->buf_old + to, old_buf + from, (size_t)stride);
                memcpy(s->buf_fuel + to, fuel_buf + from, sizeof(float) * (size_t)stride);
                memcpy(s->buf_elev + to, elev_buf + from, sizeof(float) * (size_t)stride);
            }
            free(old_buf);
            free(new_buf);
            free(fuel_buf);
            free(elev_buf);
        }
        d->y0 = new_a;
        d->ny = new_rows[me];
        point_into_window(s);

        /* the received rows go to their place in the window */
        for (int j = 0; j < P; j++) {
            if (rcount[j] == 0) continue;
            int a = new_a > old_y0[j] ? new_a : old_y0[j];
            for (int k = 0; k < rcount[j]; k++) {
                const uint8_t *row = recv + (size_t)(rdispl[j] + k) * row_bytes;
                size_t local = (size_t)(a + k - new_a + 1) * stride;
                memcpy(s->old_state + local + 1, row, (size_t)nx);
                memcpy(s->fuel + local, row + nx, sizeof(float) * (size_t)stride);
                memcpy(s->elev + local, row + nx + sizeof(float) * (size_t)stride,
                       sizeof(float) * (size_t)stride);
            }
        }
        free(send);
        free(recv);
        free(s->row_work);
        s->row_work = calloc((size_t)d->ny + 2, sizeof(double));
        if (!s->row_work)
            MPI_Abort(d->comm, 1);

        /* Border rows of fuel and elevation from the new neighbours. At the edge of the
           grid there is no neighbour (MPI_PROC_NULL) and they stay 0, as landscape_fill
           leaves them. */
        float *maps[2] = { s->fuel, s->elev };
        for (int m = 0; m < 2; m++) {
            float *f = maps[m];
            MPI_Sendrecv(f + stride, stride, MPI_FLOAT, d->north, 11,
                         f + (size_t)(d->ny + 1) * stride, stride, MPI_FLOAT, d->south, 11,
                         d->comm, MPI_STATUS_IGNORE);
            MPI_Sendrecv(f + (size_t)d->ny * stride, stride, MPI_FLOAT, d->south, 12,
                         f, stride, MPI_FLOAT, d->north, 12, d->comm, MPI_STATUS_IGNORE);
        }

        /* the halo column type depends on the number of rows */
        halo_free(&s->halo);
        halo_init(&s->halo, d);

        /* tile bookkeeping for the new rows: counted again in the next step */
        free(s->tile_burning);
        free(s->tile_burning_next);
        free(s->tile_same);
        free(s->tile_updated);
        s->tiles_y = (d->ny + s->p.skip_tiles - 1) / s->p.skip_tiles;
        size_t tiles = (size_t)s->tiles_x * (size_t)s->tiles_y;
        s->tile_burning = calloc(tiles, sizeof(int));
        s->tile_burning_next = calloc(tiles, sizeof(int));
        s->tile_same = calloc(tiles, 1);         /* 0 = copy skipped tiles once */
        s->tile_updated = calloc(tiles, 1);
        if (!s->tile_burning || !s->tile_burning_next || !s->tile_same || !s->tile_updated)
            MPI_Abort(d->comm, 1);
        s->tiles_ready = 0;

        long long moved = 0;                     /* rows that changed rank, same on every rank */
        for (int k = 0; k < P; k++) {
            int a = old_y0[k] > new_y0[k] ? old_y0[k] : new_y0[k];
            int b = old_y0[k] + old_rows[k] < new_y0[k] + new_rows[k]
                ? old_y0[k] + old_rows[k] : new_y0[k] + new_rows[k];
            moved += new_rows[k] - (b > a ? b - a : 0);
        }
        s->rows_moved += moved;
        s->rebalances++;
    }

    free(old_rows); free(old_y0); free(new_rows); free(new_y0);
    free(scount); free(sdispl); free(rcount); free(rdispl);
    free(all_work);
    s->t_rebalance += step_seconds(s) - t0;
}
#endif

void sim_step(Sim *s)
{
    s->step++;
    if (s->p.skip_tiles > 0 && !s->tiles_ready)
        tiles_start(s);
#ifdef USE_MPI
    if (s->p.overlap && s->d.size > 1) {
        step_overlap(s);
    } else
#endif
    {
        double t0 = step_seconds(s);
        halo_exchange(&s->halo, &s->d, s->old_state);
        double t1 = step_seconds(s);
        update_block(s, 1, s->d.ny, 1, s->d.nx, (uint64_t)s->step);
        double compute = step_seconds(s) - t1;
        s->t_halo += t1 - t0;
        s->t_compute += compute;
        if (s->p.overlap)
            s->t_interior += compute; /* one rank has no incoming halos */
    }

    if (s->p.skip_tiles > 0)
        tiles_finish(s);   /* counted in t_total, not in t_compute */
    uint8_t *tmp = s->old_state;
    s->old_state = s->new_state;
    s->new_state = tmp;
    tmp = s->buf_old;
    s->buf_old = s->buf_new;
    s->buf_new = tmp;
#ifdef USE_MPI
    if (s->p.rebalance > 0 && s->d.size > 1 && s->step % s->p.rebalance == 0)
        rebalance(s);
#endif
}

int sim_steps_done(const Sim *s)
{
    return s->step;
}

void sim_reset_times(Sim *s)
{
    s->t_halo = 0.0;
    s->t_compute = 0.0;
    s->t_post = s->t_wait = s->t_interior = s->t_boundary = 0.0;
    s->tiles_updated = s->tiles_total = 0;
    s->rebalances = s->rows_moved = 0;
    s->t_rebalance = 0.0;
}

void sim_rebalance_stats(const Sim *s, long long *rebalances, long long *rows_moved,
                         double *t_rebalance)
{
    *rebalances = s->rebalances;
    *rows_moved = s->rows_moved;
    *t_rebalance = s->t_rebalance;
}

void sim_tile_counts(const Sim *s, long long *updated, long long *total)
{
    *updated = s->tiles_updated;
    *total = s->tiles_total;
}

void sim_overlap_times(const Sim *s, double times[4])
{
    times[0] = s->t_post;
    times[1] = s->t_wait;
    times[2] = s->t_interior;
    times[3] = s->t_boundary;
}

void sim_times(const Sim *s, double *t_halo, double *t_compute)
{
    *t_halo = s->t_halo;
    *t_compute = s->t_compute;
}

void sim_rank_grid(const Sim *s, int *px, int *py)
{
    *px = s->d.px;
    *py = s->d.py;
}

long long sim_count_burning(const Sim *s)
{
    long long n = 0;
    for (int r = 1; r <= s->d.ny; r++)
        for (int c = 1; c <= s->d.nx; c++)
            if (is_burning(s->old_state[r * s->stride + c], s->rules.burn_steps))
                n++;
    return sum_ranks(s, n);
}

long long sim_count_burnt(const Sim *s)
{
    long long n = 0;
    for (int r = 1; r <= s->d.ny; r++)
        for (int c = 1; c <= s->d.nx; c++)
            if (s->old_state[r * s->stride + c] == STATE_BURNT)
                n++;
    return sum_ranks(s, n);
}

uint64_t sim_checksum(const Sim *s)
{
    uint64_t sum = 0;
    for (int r = 1; r <= s->d.ny; r++) {
        for (int c = 1; c <= s->d.nx; c++) {
            uint64_t cell = global_cell(s, r, c);
            sum += mix64((cell << 8) | s->old_state[r * s->stride + c]);
        }
    }
#ifdef USE_MPI
    /* unsigned addition wraps around, so the order of the ranks does not matter */
    uint64_t total;
    MPI_Allreduce(&sum, &total, 1, MPI_UINT64_T, MPI_SUM, s->d.comm);
    sum = total;
#endif
    return sum;
}

uint8_t sim_state_at(const Sim *s, int x, int y)
{
    int lx = x - s->d.x0, ly = y - s->d.y0;
    if (lx < 0 || lx >= s->d.nx || ly < 0 || ly >= s->d.ny)
        return STATE_UNBURNT;                   /* not on this rank */
    return s->old_state[(ly + 1) * s->stride + (lx + 1)];
}

/* grey level of local cell i in the snapshot */
static uint8_t grey_of(const Sim *s, int i)
{
    uint8_t st = s->old_state[i];
    if (st == STATE_BURNT)       return 25;     /* dark: burnt */
    if (st >= 1)                 return 110;    /* medium: burning */
    if (s->fuel[i] <= 0.0f)      return 150;    /* firebreak */
    return 215;                                 /* light: unburnt */
}

static int write_image(const char *path, const uint8_t *img, int nx, int ny)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 1;
    fprintf(f, "P5\n%d %d\n255\n", nx, ny);
    size_t n = (size_t)nx * (size_t)ny;
    int bad = (fwrite(img, 1, n, f) != n);
    if (fclose(f) != 0) bad = 1;
    return bad;
}

int sim_write_pgm(const Sim *s, const char *path)
{
    const Decomp *d = &s->d;
    size_t mine_n = (size_t)d->nx * (size_t)d->ny;
    uint8_t *mine = malloc(mine_n);
    if (!mine) return 1;
    for (int r = 1; r <= d->ny; r++)
        for (int c = 1; c <= d->nx; c++)
            mine[(size_t)(r - 1) * d->nx + (c - 1)] = grey_of(s, r * s->stride + c);

    int bad = 0;
#ifdef USE_MPI
    if (d->size > 1) {
        /* rank 0 collects every block, then copies each one to its place in the picture.
           Meant for pictures of small and medium grids, not for timed runs. */
        int box[4] = { d->x0, d->y0, d->nx, d->ny };
        int *boxes = NULL, *counts = NULL, *displs = NULL;
        uint8_t *blocks = NULL, *img = NULL;
        if (d->rank == 0) {
            boxes = malloc(sizeof(int) * 4 * d->size);
            counts = malloc(sizeof(int) * d->size);
            displs = malloc(sizeof(int) * d->size);
            blocks = malloc((size_t)s->p.nx * (size_t)s->p.ny);
            img = malloc((size_t)s->p.nx * (size_t)s->p.ny);
        }
        int have_memory = (d->rank != 0) || (boxes && counts && displs && blocks && img);
        MPI_Bcast(&have_memory, 1, MPI_INT, 0, d->comm);
        if (!have_memory) {
            free(boxes); free(counts); free(displs); free(blocks); free(img);
            free(mine);
            return 1;
        }
        MPI_Gather(box, 4, MPI_INT, boxes, 4, MPI_INT, 0, d->comm);
        if (d->rank == 0) {
            int offset = 0;
            for (int k = 0; k < d->size; k++) {
                counts[k] = boxes[4 * k + 2] * boxes[4 * k + 3];
                displs[k] = offset;
                offset += counts[k];
            }
        }
        MPI_Gatherv(mine, (int)mine_n, MPI_UNSIGNED_CHAR, blocks, counts, displs,
                    MPI_UNSIGNED_CHAR, 0, d->comm);
        if (d->rank == 0) {
            for (int k = 0; k < d->size; k++) {
                int x0 = boxes[4 * k], y0 = boxes[4 * k + 1], bnx = boxes[4 * k + 2], bny = boxes[4 * k + 3];
                const uint8_t *b = blocks + displs[k];
                for (int y = 0; y < bny; y++)
                    memcpy(img + (size_t)(y0 + y) * s->p.nx + x0, b + (size_t)y * bnx, (size_t)bnx);
            }
            bad = write_image(path, img, s->p.nx, s->p.ny);
            free(boxes); free(counts); free(displs); free(blocks); free(img);
        }
        MPI_Bcast(&bad, 1, MPI_INT, 0, d->comm);
        free(mine);
        return bad;
    }
#endif
    bad = write_image(path, mine, d->nx, d->ny);
    free(mine);
    return bad;
}
