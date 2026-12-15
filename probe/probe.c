/*
 * probe.c — QNX RTBench in-guest probe.
 *
 * Runs determinism benchmarks on QNX 8.0 as SCHED_FIFO threads and prints
 * one JSON object per scenario to stdout as:
 *     QRTBENCH-JSON {...}
 * followed by a final line:
 *     QRTBENCH-DONE
 *
 * Scenarios:
 *   timer    M1  periodic timer jitter (timer_create, 1 ms or 10 ms period)
 *   msg      M2  message-passing round-trip (ChannelCreate/MsgSend/MsgReply)
 *   priority M3  priority inversion, plain mutex vs PTHREAD_PRIO_INHERIT
 *   load     M4  M1 repeated under low- and high-priority background load
 *   irq      M5  interrupt latency (RTC periodic interrupt, IRQ 8):
 *             wakeup jitter vs the 128 Hz grid + inter-wakeup period
 *             (InterruptAttachEvent + InterruptWait; the ISR-handler
 *             form of InterruptAttach returns EINVAL in this guest)
 *
 * No third-party dependencies: libc + pthread only. Timing uses ClockCycles()
 * (sub-microsecond resolution) with threads pinned to CPU 0, because
 * per-CPU cycle counters are not synchronized on SMP.
 *
 * Build (on the host):  qcc -O2 -o probe probe.c
 */

#define _QNX_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <pthread.h>
#include <semaphore.h>
#include <sched.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <hw/inout.h>

#define HIST_BINS 20
#define DEFAULT_ITERS      10000
#define DEFAULT_M4_ITERS    4000
/* Default 10 ms period: at 1 ms under QEMU TCG the per-wakeup sigwait
 * cycle costs a large part of the period, so the loop never catches up
 * and most wakeups come out late (a bimodal lateness distribution). At
 * 10 ms there is slack to catch up. Use --period-us 1000 to reproduce
 * the 1 ms case; on real hardware or under KVM it is expected to
 * behave. */
#define DEFAULT_PERIOD_US   10000
#define DEFAULT_TRIALS        20
#define TIMER_SIGNAL       SIGALRM

static uint64_t g_cycles_per_sec = 0;

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static double cycles_to_us(uint64_t c)
{
    return (double)c * 1.0e6 / (double)g_cycles_per_sec;
}

/* Busy-spin for approximately `us` microseconds of guest (cycle) time. */
static void spin_us(uint64_t us)
{
    uint64_t end = ClockCycles() + us * g_cycles_per_sec / 1000000ULL;
    while (ClockCycles() < end) {
        /* spin */
    }
}

/* Pin the calling thread to CPU 0. Best effort: ignore failure. */
static void pin_cpu0(void)
{
    ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)0x1);
}

/* Make the calling thread SCHED_FIFO at the given priority.
 * Records success/failure globally so the env block can report it. */
static int g_sched_fifo_ok = -1;   /* -1 = not tried, 0 = failed, 1 = ok */
static int g_sched_errno = 0;

static int make_fifo(int prio)
{
    struct sched_param param;
    int rc;
    memset(&param, 0, sizeof(param));
    param.sched_priority = prio;
    rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (g_sched_fifo_ok < 0) {
        g_sched_fifo_ok = (rc == 0) ? 1 : 0;
        g_sched_errno = (rc == 0) ? 0 : rc;
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* statistics                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    double min, mean, p50, p95, p99, max;
    uint64_t misses;    /* samples > period_us (timer scenarios only) */
    uint64_t overruns;  /* timer_getoverrun() total (timer scenarios) */
} stats_t;

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    if (x < y) return -1;
    if (x > y) return 1;
    return 0;
}

static void compute_stats(double *s, size_t n, double period_us, stats_t *st)
{
    size_t i;
    double sum = 0.0;
    uint64_t misses = 0;

    qsort(s, n, sizeof(double), cmp_double);
    st->min = s[0];
    st->max = s[n - 1];
    for (i = 0; i < n; i++) {
        sum += s[i];
        if (period_us > 0.0 && s[i] > period_us)
            misses++;
    }
    st->mean = sum / (double)n;
    st->p50 = s[(size_t)(0.50 * (double)(n - 1))];
    st->p95 = s[(size_t)(0.95 * (double)(n - 1))];
    st->p99 = s[(size_t)(0.99 * (double)(n - 1))];
    st->misses = misses;
    st->overruns = 0;
}

/* Equal-width histogram over [min, max]; counts stored in bins[]. */
static void compute_hist(const double *s, size_t n, double min, double max,
                         uint64_t *bins, double *hist_min, double *hist_max)
{
    size_t i;
    double width;

    memset(bins, 0, HIST_BINS * sizeof(uint64_t));
    *hist_min = min;
    *hist_max = max;
    if (max <= min) {
        bins[0] = (uint64_t)n;
        return;
    }
    width = (max - min) / HIST_BINS;
    for (i = 0; i < n; i++) {
        int b = (int)((s[i] - min) / width);
        if (b >= HIST_BINS) b = HIST_BINS - 1;
        if (b < 0) b = 0;
        bins[b]++;
    }
}

static void print_hist_bins(const uint64_t *bins)
{
    int i;
    printf("[");
    for (i = 0; i < HIST_BINS; i++) {
        printf("%s%llu", i ? "," : "", (unsigned long long)bins[i]);
    }
    printf("]");
}

static void emit_error(const char *scenario, const char *message)
{
    printf("QRTBENCH-JSON {\"type\":\"error\",\"scenario\":\"%s\","
           "\"message\":\"%s\"}\n", scenario, message);
    fflush(stdout);
}

/* Print one result object (the caller supplies the histogram).
 * `extra` is an optional raw JSON fragment (without leading comma) that is
 * appended after hist_bins, or NULL. */
static void emit_result_line(const char *scenario, int n,
                             const stats_t *st, int period_us,
                             double hist_min, double hist_max,
                             const uint64_t *bins, const char *extra)
{
    printf("QRTBENCH-JSON {\"type\":\"result\",\"scenario\":\"%s\",\"n\":%d,"
           "\"unit\":\"us\",\"min\":%.3f,\"mean\":%.3f,\"p50\":%.3f,"
           "\"p95\":%.3f,\"p99\":%.3f,\"max\":%.3f,\"misses\":%llu,"
           "\"overruns\":%llu,\"period_us\":%d,\"hist_min\":%.3f,"
           "\"hist_max\":%.3f,\"hist_bins\":",
           scenario, n,
           st->min, st->mean, st->p50, st->p95, st->p99, st->max,
           (unsigned long long)st->misses,
           (unsigned long long)st->overruns,
           period_us, hist_min, hist_max);
    print_hist_bins(bins);
    if (extra != NULL)
        printf(",%s", extra);
    printf("}\n");
    fflush(stdout);
}

/* ------------------------------------------------------------------ */
/* environment block                                                   */
/* ------------------------------------------------------------------ */

static void emit_env(void)
{
    struct utsname un;
    struct timespec res;
    struct _clockperiod cp;
    long ncpus;
    int tick_ns = -1;
    int pol = -1;
    struct sched_param sp;

    memset(&un, 0, sizeof(un));
    uname(&un);
    if (clock_getres(CLOCK_MONOTONIC, &res) != 0)
        res.tv_nsec = -1;
    if (ClockPeriod(CLOCK_MONOTONIC, NULL, &cp, 0) == 0)
        tick_ns = (int)cp.nsec;
    ncpus = sysconf(_SC_NPROCESSORS_ONLN);
    memset(&sp, 0, sizeof(sp));
    pthread_getschedparam(pthread_self(), &pol, &sp);

    printf("QRTBENCH-JSON {\"type\":\"env\",\"sysname\":\"%s\","
           "\"release\":\"%s\",\"version\":\"%s\",\"machine\":\"%s\","
           "\"cycles_per_sec\":%llu,\"clock_res_ns\":%ld,"
           "\"tick_ns\":%d,\"ncpus\":%ld,"
           "\"sched_fifo_min\":%d,\"sched_fifo_max\":%d,"
           "\"sched_fifo_ok\":%d,\"sched_errno\":%d,"
           "\"main_policy\":%d,\"main_prio\":%d}\n",
           un.sysname, un.release, un.version, un.machine,
           (unsigned long long)g_cycles_per_sec,
           (long)res.tv_nsec, tick_ns, ncpus,
           sched_get_priority_min(SCHED_FIFO),
           sched_get_priority_max(SCHED_FIFO),
           g_sched_fifo_ok, g_sched_errno, pol, sp.sched_priority);
    fflush(stdout);
}

/* ------------------------------------------------------------------ */
/* background load thread (M4)                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    volatile sig_atomic_t *stop;
    int prio;
    int duty_us;    /* busy-spin microseconds per cycle */
    int sleep_us;   /* nanosleep microseconds per cycle */
} load_params_t;

static load_params_t g_load_params;

static void *load_worker(void *arg)
{
    load_params_t *p = &g_load_params;
    struct timespec ts;
    (void)arg;

    pin_cpu0();
    make_fifo(p->prio);
    while (!*(p->stop)) {
        spin_us((uint64_t)p->duty_us);
        ts.tv_sec = p->sleep_us / 1000000;
        ts.tv_nsec = (p->sleep_us % 1000000) * 1000;
        nanosleep(&ts, NULL);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* M1 / M4 — periodic timer jitter                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    int iters;
    int period_us;
    double *samples;      /* lateness in us (ClockCycles), one per wakeup */
    uint64_t overruns;
    int error;            /* errno on failure */
    int64_t mono_drift_us; /* (mono time elapsed) - (iters * period), us.
                            * Cross-check that the cycle clock and the
                            * monotonic clock agree on the total duration. */
} timer_ctx_t;

static int64_t ts_to_ns(const struct timespec *ts)
{
    return (int64_t)ts->tv_sec * 1000000000LL + (int64_t)ts->tv_nsec;
}

/* Runs the timer loop in the calling thread (must be SCHED_FIFO).
 *
 * The hot loop is deliberately lean: one sigwait + one ClockCycles() read
 * per wakeup. Per-iteration clock_gettime()/timer_getoverrun() calls were
 * measured to cost a large slice of wall time each under QEMU TCG — the
 * whole period at 1 ms — so the loop could never catch up and every wakeup
 * came out late. Overruns are read once at the end; the monotonic
 * cross-check is a single start/end drift measurement. */
static int run_timer_loop(timer_ctx_t *ctx)
{
    timer_t tid;
    struct sigevent sev;
    struct itimerspec its;
    sigset_t set;
    uint64_t period_cycles, expected;
    struct timespec ts0, ts1;
    int i, sig = 0;

    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_SIGNAL;
    sev.sigev_signo = TIMER_SIGNAL;
    if (timer_create(CLOCK_MONOTONIC, &sev, &tid) != 0)
        return errno;

    sigemptyset(&set);
    sigaddset(&set, TIMER_SIGNAL);

    memset(&its, 0, sizeof(its));
    its.it_value.tv_sec = ctx->period_us / 1000000;
    its.it_value.tv_nsec = (ctx->period_us % 1000000) * 1000;
    its.it_interval = its.it_value;
    if (timer_settime(tid, 0, &its, NULL) != 0) {
        int e = errno;
        timer_delete(tid);
        return e;
    }

    period_cycles = (uint64_t)ctx->period_us * g_cycles_per_sec / 1000000ULL;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    expected = ClockCycles() + period_cycles;
    ctx->overruns = 0;
    for (i = 0; i < ctx->iters; i++) {
        uint64_t now;
        if (sigwait(&set, &sig) != 0)
            break;
        now = ClockCycles();
        /* Lateness vs the ideal schedule; early wakeups clamp to 0. */
        ctx->samples[i] = now >= expected
            ? cycles_to_us(now - expected) : 0.0;
        expected += period_cycles;
    }
    clock_gettime(CLOCK_MONOTONIC, &ts1);
    {
        int ov = timer_getoverrun(tid);
        if (ov > 0)
            ctx->overruns = (uint64_t)ov;
    }
    timer_delete(tid);
    ctx->mono_drift_us =
        (int64_t)((ts_to_ns(&ts1) - ts_to_ns(&ts0)) / 1000)
        - (int64_t)ctx->iters * (int64_t)ctx->period_us;
    return (i == ctx->iters) ? 0 : EINTR;
}

static void *timer_worker(void *arg)
{
    timer_ctx_t *ctx = (timer_ctx_t *)arg;
    pin_cpu0();
    make_fifo(10);
    ctx->error = run_timer_loop(ctx);
    return NULL;
}

/*
 * Run the timer scenario. If load_stop != NULL, a background load thread
 * runs for the whole measurement (M4); otherwise it is a plain M1 run.
 */
static void run_timer_scenario(const char *name, int iters, int period_us,
                               volatile sig_atomic_t *load_stop,
                               int load_prio, int load_duty_us,
                               int load_sleep_us)
{
    timer_ctx_t ctx;
    pthread_t th, load_th;
    stats_t st;
    uint64_t bins[HIST_BINS];
    double hist_min, hist_max;
    char extra[256];

    ctx.iters = iters;
    ctx.period_us = period_us;
    ctx.overruns = 0;
    ctx.error = 0;
    ctx.mono_drift_us = 0;
    ctx.samples = malloc(sizeof(double) * (size_t)iters);
    if (ctx.samples == NULL) {
        emit_error(name, "out of memory");
        return;
    }

    if (load_stop != NULL) {
        g_load_params.stop = load_stop;
        g_load_params.prio = load_prio;
        g_load_params.duty_us = load_duty_us;
        g_load_params.sleep_us = load_sleep_us;
        if (pthread_create(&load_th, NULL, load_worker, NULL) != 0) {
            emit_error(name, "failed to create load thread");
            free(ctx.samples);
            return;
        }
    }

    if (pthread_create(&th, NULL, timer_worker, &ctx) != 0) {
        emit_error(name, "failed to create timer thread");
        free(ctx.samples);
        return;
    }
    pthread_join(th, NULL);
    if (load_stop != NULL) {
        *load_stop = 1;
        pthread_join(load_th, NULL);
    }

    if (ctx.error != 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "timer loop failed, errno %d", ctx.error);
        emit_error(name, msg);
        free(ctx.samples);
        return;
    }

    compute_stats(ctx.samples, (size_t)iters, (double)period_us, &st);
    st.overruns = ctx.overruns;
    compute_hist(ctx.samples, (size_t)iters, st.min, st.max, bins,
                 &hist_min, &hist_max);
    snprintf(extra, sizeof(extra), "\"mono_drift_us\":%lld",
             (long long)ctx.mono_drift_us);
    emit_result_line(name, iters, &st, period_us, hist_min, hist_max, bins,
                     extra);
    free(ctx.samples);
}

/* ------------------------------------------------------------------ */
/* M2 — message-passing round-trip                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t seq;
    uint32_t cmd;   /* 0 = ping, 1 = done */
    char pad[56];
} rt_msg_t;         /* 64 bytes */

typedef struct {
    int chid;
    int ready;
    pthread_mutex_t m;
    pthread_cond_t c;
} msg_ctx_t;

static void *msg_server(void *arg)
{
    msg_ctx_t *ctx = (msg_ctx_t *)arg;
    rt_msg_t msg;

    pin_cpu0();
    make_fifo(10);
    ctx->chid = ChannelCreate(0);
    pthread_mutex_lock(&ctx->m);
    ctx->ready = 1;
    pthread_cond_signal(&ctx->c);
    pthread_mutex_unlock(&ctx->m);
    if (ctx->chid < 0)
        return NULL;
    for (;;) {
        int rcvid = MsgReceive(ctx->chid, &msg, sizeof(msg), NULL);
        if (rcvid < 0)
            break;
        MsgReply(rcvid, 0, &msg, sizeof(msg));
        if (msg.cmd == 1)
            break;
    }
    return NULL;
}

typedef struct {
    msg_ctx_t *ctx;
    int iters;
    double *samples;
    int error;
} msg_client_t;

static void *msg_client(void *arg)
{
    msg_client_t *mc = (msg_client_t *)arg;
    rt_msg_t smsg, rmsg;
    int coid, i;

    pin_cpu0();
    make_fifo(10);

    pthread_mutex_lock(&mc->ctx->m);
    while (!mc->ctx->ready)
        pthread_cond_wait(&mc->ctx->c, &mc->ctx->m);
    pthread_mutex_unlock(&mc->ctx->m);

    if (mc->ctx->chid < 0) {
        mc->error = ENXIO;
        return NULL;
    }
    coid = ConnectAttach(ND_LOCAL_NODE, 0, mc->ctx->chid,
                         _NTO_SIDE_CHANNEL, 0);
    if (coid < 0) {
        mc->error = errno;
        return NULL;
    }
    memset(&smsg, 0, sizeof(smsg));
    smsg.cmd = 0;
    for (i = 0; i < mc->iters; i++) {
        uint64_t t0, t1;
        smsg.seq = (uint32_t)i;
        t0 = ClockCycles();
        if (MsgSend(coid, &smsg, sizeof(smsg), &rmsg, sizeof(rmsg)) < 0) {
            mc->error = errno;
            break;
        }
        t1 = ClockCycles();
        mc->samples[i] = cycles_to_us(t1 - t0);
    }
    /* Tell the server to stop. */
    smsg.cmd = 1;
    MsgSend(coid, &smsg, sizeof(smsg), &rmsg, sizeof(rmsg));
    ConnectDetach(coid);
    return NULL;
}

static void run_msg_scenario(int iters)
{
    msg_ctx_t ctx;
    msg_client_t mc;
    pthread_t server_th, client_th;
    stats_t st;
    uint64_t bins[HIST_BINS];
    double hist_min, hist_max;

    memset(&ctx, 0, sizeof(ctx));
    pthread_mutex_init(&ctx.m, NULL);
    pthread_cond_init(&ctx.c, NULL);

    mc.ctx = &ctx;
    mc.iters = iters;
    mc.error = 0;
    mc.samples = malloc(sizeof(double) * (size_t)iters);
    if (mc.samples == NULL) {
        emit_error("msg", "out of memory");
        return;
    }

    if (pthread_create(&server_th, NULL, msg_server, &ctx) != 0) {
        emit_error("msg", "failed to create server thread");
        free(mc.samples);
        return;
    }
    if (pthread_create(&client_th, NULL, msg_client, &mc) != 0) {
        emit_error("msg", "failed to create client thread");
        free(mc.samples);
        return;
    }
    pthread_join(client_th, NULL);
    pthread_join(server_th, NULL);

    if (mc.error != 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "message passing failed, errno %d",
                 mc.error);
        emit_error("msg", msg);
        free(mc.samples);
        return;
    }

    compute_stats(mc.samples, (size_t)iters, -1.0, &st);
    compute_hist(mc.samples, (size_t)iters, st.min, st.max, bins,
                 &hist_min, &hist_max);
    emit_result_line("msg", iters, &st, -1, hist_min, hist_max, bins, NULL);
    free(mc.samples);
}

/* ------------------------------------------------------------------ */
/* M3 — priority inversion                                             */
/* ------------------------------------------------------------------ */

#define PI_HOLD_WORK_US 100000   /* low thread's work while holding mutex */
#define PI_HOG_US      500000    /* medium thread's CPU spin */

/*
 * Worker threads are created ONCE per mutex config and reused for every
 * trial, because pthread_create under QEMU TCG can take longer than the low
 * thread's whole hold before the new thread first runs. With per-trial
 * creation the hog started only after the low thread had finished, so no
 * inversion was ever observed (both configs reported the hold time alone).
 * Pre-created threads are woken per trial with semaphores, quickly enough
 * to fit the windows.
 *
 * Per trial, main:
 *   1. posts sem_low_go  -> low locks the mutex, posts sem_holding
 *   2. waits sem_holding -> posts sem_hog_go + sem_high_go
 *   3. hog spins 500 ms (prio 8); high blocks on the mutex (prio 10)
 *   4. waits for all three sem_*_done
 * Plain mutex: low (prio 5) is starved by the hog until the hog
 * finishes; high waits out the hog's 500 ms spin. PI mutex: low inherits
 * prio 10 when high blocks, preempts the hog, finishes its 100 ms hold;
 * high waits only the hold.
 */

typedef struct {
    pthread_mutex_t test_mutex;
    sem_t sem_low_go, sem_hog_go, sem_high_go;
    sem_t sem_holding;
    sem_t sem_low_done, sem_hog_done, sem_high_done;
    volatile sig_atomic_t stop;
    double wait_us;
    double low_wall_us;   /* wall time of low's hold-work spin */
    double hog_wall_us;   /* wall time of the hog's spin */
    /* Scheduling self-check: make_fifo return code + actual policy/prio
     * of each worker (proves whether SCHED_FIFO really took effect). */
    int low_frc, low_pol, low_prio;
    int hog_frc, hog_pol, hog_prio;
    int high_frc, high_pol, high_prio;
    /* Timeline (CLOCK_MONOTONIC ns, absolute) for trial interleaving. */
    int64_t t_trial_start;
    int64_t t_low_lock, t_low_spin_start, t_low_spin_end, t_low_unlock;
    int64_t t_hog_start, t_hog_spin_start, t_hog_spin_end;
    int64_t t_high_start, t_high_t0, t_high_t1;
} pi_ctx_t;

static int64_t mono_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts_to_ns(&ts);
}

static void sem_wait_unintr(sem_t *sem)
{
    while (sem_wait(sem) != 0 && errno == EINTR) {
        /* retry */
    }
}

static void record_sched(pi_ctx_t *ctx, int which, int frc)
{
    int pol = -1;
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    pthread_getschedparam(pthread_self(), &pol, &sp);
    if (which == 0) {
        ctx->low_frc = frc; ctx->low_pol = pol; ctx->low_prio = sp.sched_priority;
    } else if (which == 1) {
        ctx->hog_frc = frc; ctx->hog_pol = pol; ctx->hog_prio = sp.sched_priority;
    } else {
        ctx->high_frc = frc; ctx->high_pol = pol; ctx->high_prio = sp.sched_priority;
    }
}

static void *pi_low(void *arg)
{
    pi_ctx_t *ctx = (pi_ctx_t *)arg;
    struct timespec t0, t1;
    pin_cpu0();
    record_sched(ctx, 0, make_fifo(5));
    for (;;) {
        sem_wait_unintr(&ctx->sem_low_go);
        if (ctx->stop)
            break;
        pthread_mutex_lock(&ctx->test_mutex);
        ctx->t_low_lock = mono_now_ns();
        sem_post(&ctx->sem_holding);
        clock_gettime(CLOCK_MONOTONIC, &t0);
        ctx->t_low_spin_start = ts_to_ns(&t0);
        spin_us(PI_HOLD_WORK_US);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        ctx->t_low_spin_end = ts_to_ns(&t1);
        ctx->low_wall_us =
            (double)(ts_to_ns(&t1) - ts_to_ns(&t0)) / 1000.0;
        pthread_mutex_unlock(&ctx->test_mutex);
        ctx->t_low_unlock = mono_now_ns();
        sem_post(&ctx->sem_low_done);
    }
    return NULL;
}

static void *pi_hog(void *arg)
{
    pi_ctx_t *ctx = (pi_ctx_t *)arg;
    struct timespec t0, t1;
    pin_cpu0();
    record_sched(ctx, 1, make_fifo(8));
    for (;;) {
        sem_wait_unintr(&ctx->sem_hog_go);
        if (ctx->stop)
            break;
        ctx->t_hog_start = mono_now_ns();
        clock_gettime(CLOCK_MONOTONIC, &t0);
        ctx->t_hog_spin_start = ts_to_ns(&t0);
        spin_us(PI_HOG_US);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        ctx->t_hog_spin_end = ts_to_ns(&t1);
        ctx->hog_wall_us =
            (double)(ts_to_ns(&t1) - ts_to_ns(&t0)) / 1000.0;
        sem_post(&ctx->sem_hog_done);
    }
    return NULL;
}

static void *pi_high(void *arg)
{
    pi_ctx_t *ctx = (pi_ctx_t *)arg;
    uint64_t t0, t1;
    pin_cpu0();
    record_sched(ctx, 2, make_fifo(10));
    for (;;) {
        sem_wait_unintr(&ctx->sem_high_go);
        if (ctx->stop)
            break;
        ctx->t_high_start = mono_now_ns();
        t0 = ClockCycles();
        ctx->t_high_t0 = mono_now_ns();
        pthread_mutex_lock(&ctx->test_mutex);
        t1 = ClockCycles();
        ctx->t_high_t1 = mono_now_ns();
        ctx->wait_us = cycles_to_us(t1 - t0);
        pthread_mutex_unlock(&ctx->test_mutex);
        sem_post(&ctx->sem_high_done);
    }
    return NULL;
}

static void run_priority_scenario(int trials)
{
    const char *names[2] = { "priority_plain", "priority_pi" };
    /* NOTE: the "plain" protocol is PTHREAD_PRIO_NONE (=1). Do NOT use
     * PTHREAD_MUTEX_DEFAULT here: it is a mutex *type* constant whose
     * value (0) collides with PTHREAD_PRIO_INHERIT (also 0), so the
     * "plain" config silently got priority inheritance — both configs
     * measured the same until this was caught (see schedtest). */
    int protocols[2] = { PTHREAD_PRIO_NONE, PTHREAD_PRIO_INHERIT };
    int cfg, t;

    for (cfg = 0; cfg < 2; cfg++) {
        double *samples = malloc(sizeof(double) * (size_t)trials);
        stats_t st;
        uint64_t bins[HIST_BINS];
        double hist_min, hist_max;
        double low_wall_sum = 0.0, hog_wall_sum = 0.0, wait_mono_sum = 0.0;
        pi_ctx_t first;   /* trial 0 timeline, for the interleaving */
        char extra[1024];
        pi_ctx_t ctx;
        pthread_mutexattr_t attr;
        pthread_t low_th, hog_th, high_th;
        int created_low = 0, created_hog = 0, created_high = 0;

        if (samples == NULL) {
            emit_error(names[cfg], "out of memory");
            continue;
        }
        memset(&ctx, 0, sizeof(ctx));
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_setprotocol(&attr, protocols[cfg]);
        if (pthread_mutex_init(&ctx.test_mutex, &attr) != 0) {
            emit_error(names[cfg], "mutex init failed");
            pthread_mutexattr_destroy(&attr);
            free(samples);
            continue;
        }
        pthread_mutexattr_destroy(&attr);
        sem_init(&ctx.sem_low_go, 0, 0);
        sem_init(&ctx.sem_hog_go, 0, 0);
        sem_init(&ctx.sem_high_go, 0, 0);
        sem_init(&ctx.sem_holding, 0, 0);
        sem_init(&ctx.sem_low_done, 0, 0);
        sem_init(&ctx.sem_hog_done, 0, 0);
        sem_init(&ctx.sem_high_done, 0, 0);
        ctx.stop = 0;

        created_low = pthread_create(&low_th, NULL, pi_low, &ctx) == 0;
        created_hog = pthread_create(&hog_th, NULL, pi_hog, &ctx) == 0;
        created_high = pthread_create(&high_th, NULL, pi_high, &ctx) == 0;
        if (!created_low || !created_hog || !created_high) {
            emit_error(names[cfg], "failed to create worker threads");
            ctx.stop = 1;
            sem_post(&ctx.sem_low_go);
            sem_post(&ctx.sem_hog_go);
            sem_post(&ctx.sem_high_go);
            if (created_low) pthread_join(low_th, NULL);
            if (created_hog) pthread_join(hog_th, NULL);
            if (created_high) pthread_join(high_th, NULL);
            pthread_mutex_destroy(&ctx.test_mutex);
            free(samples);
            continue;
        }

        for (t = 0; t < trials; t++) {
            ctx.t_trial_start = mono_now_ns();
            sem_post(&ctx.sem_low_go);
            sem_wait_unintr(&ctx.sem_holding);
            /* Low holds the mutex now. Start the hog and the high
             * thread at once. */
            sem_post(&ctx.sem_hog_go);
            sem_post(&ctx.sem_high_go);
            sem_wait_unintr(&ctx.sem_high_done);
            sem_wait_unintr(&ctx.sem_hog_done);
            sem_wait_unintr(&ctx.sem_low_done);
            samples[t] = ctx.wait_us;
            low_wall_sum += ctx.low_wall_us;
            hog_wall_sum += ctx.hog_wall_us;
            wait_mono_sum +=
                (double)(ctx.t_high_t1 - ctx.t_high_t0) / 1000.0;
            if (t == 0)
                first = ctx;
        }

        /* Stop the workers. */
        ctx.stop = 1;
        sem_post(&ctx.sem_low_go);
        sem_post(&ctx.sem_hog_go);
        sem_post(&ctx.sem_high_go);
        pthread_join(low_th, NULL);
        pthread_join(hog_th, NULL);
        pthread_join(high_th, NULL);

        compute_stats(samples, (size_t)trials, -1.0, &st);
        compute_hist(samples, (size_t)trials, st.min, st.max, bins,
                     &hist_min, &hist_max);
        snprintf(extra, sizeof(extra),
                 "\"low_wall_mean_us\":%.1f,\"hog_wall_mean_us\":%.1f,"
                 "\"wait_mono_mean_us\":%.1f,"
                 "\"sched\":{\"low\":{\"rc\":%d,\"pol\":%d,\"prio\":%d},"
                 "\"hog\":{\"rc\":%d,\"pol\":%d,\"prio\":%d},"
                 "\"high\":{\"rc\":%d,\"pol\":%d,\"prio\":%d}},"
                 "\"timeline0_ms\":{\"low_lock\":%.1f,"
                 "\"low_spin_start\":%.1f,\"low_spin_end\":%.1f,"
                 "\"low_unlock\":%.1f,\"hog_start\":%.1f,"
                 "\"hog_spin_start\":%.1f,\"hog_spin_end\":%.1f,"
                 "\"high_start\":%.1f,\"high_t0\":%.1f,\"high_t1\":%.1f}",
                 low_wall_sum / trials, hog_wall_sum / trials,
                 wait_mono_sum / trials,
                 first.low_frc, first.low_pol, first.low_prio,
                 first.hog_frc, first.hog_pol, first.hog_prio,
                 first.high_frc, first.high_pol, first.high_prio,
                 (double)(first.t_low_lock - first.t_trial_start) / 1e6,
                 (double)(first.t_low_spin_start - first.t_trial_start) / 1e6,
                 (double)(first.t_low_spin_end - first.t_trial_start) / 1e6,
                 (double)(first.t_low_unlock - first.t_trial_start) / 1e6,
                 (double)(first.t_hog_start - first.t_trial_start) / 1e6,
                 (double)(first.t_hog_spin_start - first.t_trial_start) / 1e6,
                 (double)(first.t_hog_spin_end - first.t_trial_start) / 1e6,
                 (double)(first.t_high_start - first.t_trial_start) / 1e6,
                 (double)(first.t_high_t0 - first.t_trial_start) / 1e6,
                 (double)(first.t_high_t1 - first.t_trial_start) / 1e6);
        emit_result_line(names[cfg], trials, &st, -1,
                         hist_min, hist_max, bins, extra);
        pthread_mutex_destroy(&ctx.test_mutex);
        sem_destroy(&ctx.sem_low_go);
        sem_destroy(&ctx.sem_hog_go);
        sem_destroy(&ctx.sem_high_go);
        sem_destroy(&ctx.sem_holding);
        sem_destroy(&ctx.sem_low_done);
        sem_destroy(&ctx.sem_hog_done);
        sem_destroy(&ctx.sem_high_done);
        free(samples);
    }
}

/* ------------------------------------------------------------------ */
/* M5 — interrupt latency (RTC periodic interrupt, IRQ 8)               */
/* ------------------------------------------------------------------ */

/*
 * Interrupt latency would be measured with the only free hardware
 * IRQ source in the QEMU guest: the MC146818 real-time clock's
 * periodic interrupt (IRQ 8). The image runs `rtc hw` once at
 * startup to read the wall clock, but no driver owns the RTC
 * interrupt, so the probe can program it: set the
 * periodic-interrupt-enable (PIE) bit in CMOS register B and a rate
 * in register A, then wait on it.
 *
 * STATUS (2026-11-20): M5 is implemented but CANNOT collect data in
 * this guest image, so it is NOT in the default scenario list. The
 * full evidence is in results/stability-note.md ("M5" section).
 * In short: the RTC ticks (PF sets, regs A=0x29 B=0x42) and
 * InterruptAttachEvent(8) succeeds, but no interrupt is ever
 * delivered to the thread — not via SIGEV_INTR + InterruptWait,
 * not via the pulse + MsgReceive path the in-image drivers use.
 * The kernel side is correct (IOAPIC RTE 8 programmed: vector 62,
 * CPU 0, unmasked by the attach), but the ISA IRQ routing is stuck:
 * the 8259 PICs are fully masked (IMR 0xff/0xff) while the IMCR
 * (the register that would switch routing to the IOAPIC) reads
 * 0xff and ignores writes — it is unimplemented in this QEMU
 * machine. So no ISA IRQ can reach the CPU here. Separately,
 * InterruptAttach() with an ISR handler fails with EINVAL for
 * EVERY interrupt number (0..63, MSI 256..432), flag and handler,
 * and the LAPIC timer interrupt is exclusive to the kernel (EBUSY),
 * so there is no alternate source in this image either.
 * On a guest/host where IRQ 8 is actually delivered, the pulse
 * path in irq_worker below should work unchanged.
 *
 * Intended metric (when it runs): without an ISR there is no
 * ISR-entry timestamp, so the headline is the interrupt-driven
 * wakeup jitter — each inter-wakeup interval minus the nominal RTC
 * period (7,812.5 us at 128 Hz). The raw inter-wakeup periods are
 * reported as secondary stats. The measurement thread reads CMOS
 * register C after each wakeup to clear the RTC interrupt flag;
 * without that, the asserted IRQ line would deliver the next pulse
 * immediately. A 5 s one-shot timeout (TimerTimeout,
 * _NTO_TIMEOUT_RECEIVE) makes a dead IRQ source fail cleanly
 * instead of hanging the run.
 *
 * Why not IRQ 0 (system timer) or IRQ 4 (serial)? IRQ 0 is owned by
 * the kernel clock; IRQ 4 is owned by devc-ser8250, which carries the
 * serial console this harness depends on. The RTC is the safe source.
 *
 * Rate: 128 Hz (register A rate 9), period 7812.5 us. 2000 samples
 * take ~16 s.
 */

#define RTC_IRQ            8
#define RTC_INDEX_PORT     0x70
#define RTC_DATA_PORT      0x71
#define RTC_RATE_HZ        128
#define RTC_RATE_SELECT    9      /* 128 Hz */
#define RTC_NOMINAL_PERIOD_US (1000000.0 / RTC_RATE_HZ)
#define DEFAULT_IRQ_ITERS  2000
#define IRQ_RECV_TIMEOUT_NS 5000000000ULL  /* 5 s */

static uint8_t rtc_read(uint8_t reg)
{
    out8(RTC_INDEX_PORT, (uint8_t)(reg | 0x80)); /* bit 7 = NMI disable */
    return in8(RTC_DATA_PORT);
}

static void rtc_write(uint8_t reg, uint8_t val)
{
    out8(RTC_INDEX_PORT, (uint8_t)(reg | 0x80));
    out8(RTC_DATA_PORT, val);
}

static volatile uint64_t g_irq_isr_tsc = 0;
static struct sigevent g_irq_event;
static struct sigevent g_irq_pulse_event;

static const struct sigevent *irq_handler(void *arg, int id)
{
    (void)arg;
    (void)id;
    g_irq_isr_tsc = ClockCycles();
    (void)rtc_read(0x0C);   /* clear the RTC interrupt flag (PF/IRQF) */
    return &g_irq_event;
}

typedef struct {
    int irq_id;
    int iters;
    double *jitter;   /* inter-wakeup interval minus nominal period, us */
    double *period;   /* inter-wakeup period, us (iters-1 samples) */
    int collected;    /* wakeups collected */
    int timeouts;
    int error;        /* errno on failure */
    char errmsg[128];
} irq_ctx_t;

static const struct sigevent *irq_diag_handler(void *arg, int id)
{
    (void)arg;
    (void)id;
    return NULL;   /* no event; attach+detach immediately */
}

static void irq_diag_scan(void)
{
    /* Diagnostic (kept: it explains WHY the IRQ source is unusable
     * instead of just failing): which interrupt numbers does this
     * kernel accept? Attach+detach immediately, flags 0. A handler
     * that returns NULL is harmless if the line fires in the window. */
    int intr;
    /* Dump the kernel's interrupt-controller table first: the valid
     * logical interrupt numbers are vector_base .. vector_base +
     * num_vectors - 1 per entry. If this table is empty, no number
     * can ever attach (EINVAL for everything). */
    {
        unsigned n = SYSPAGE_ENTRY_SIZE(intrinfo) /
                     SYSPAGE_ELEMENT_SIZE(intrinfo);
        unsigned i;
        printf("QRTBENCH-DIAG syspage intrinfo: off=%u size=%u elem=%u "
               "entries=%u\n",
               _syspage_ptr->intrinfo.entry_off,
               SYSPAGE_ENTRY_SIZE(intrinfo),
               SYSPAGE_ELEMENT_SIZE(intrinfo), n);
        for (i = 0; i < n; i++) {
            struct intrinfo_entry *e = SYSPAGE_ARRAY_IDX(intrinfo, i);
            printf("QRTBENCH-DIAG  [%u] vector_base=%u num_vectors=%u "
                   "cascade=%u cpu_intr_base=%u stride=%u flags=0x%x\n",
                   i, e->vector_base, e->num_vectors,
                   e->cascade_vector, e->cpu_intr_base,
                   e->cpu_intr_stride, e->flags);
        }
    }
    printf("QRTBENCH-DIAG irq scan (flags=0), 0..63:\n");
    for (intr = 0; intr < 64; intr++) {
        int id = InterruptAttach(intr, irq_diag_handler, NULL, 0, 0);
        if (id >= 0) {
            printf("QRTBENCH-DIAG  intr %d: OK (id %d)\n", intr, id);
            InterruptDetach(id);
        } else {
            printf("QRTBENCH-DIAG  intr %d: errno %d\n", intr, errno);
        }
    }
    /* Retry the vector-mapped numbers with TRK_MSK: on x86 QNX the
     * kernel may number interrupts by vector (PIC vectors start at
     * 0x20 = 32): RTC = 0x20+8 = 40, serial = 0x20+4 = 36,
     * timer = 0x20+0 = 32. */
    {
        static const int vecs[] = {32, 36, 40};
        int i;
        for (i = 0; i < 3; i++) {
            int id = InterruptAttach(vecs[i], irq_diag_handler, NULL, 0,
                                     _NTO_INTR_FLAGS_TRK_MSK);
            if (id >= 0) {
                printf("QRTBENCH-DIAG  intr %d TRK_MSK: OK (id %d)\n",
                       vecs[i], id);
                InterruptDetach(id);
            } else {
                printf("QRTBENCH-DIAG  intr %d TRK_MSK: errno %d\n",
                       vecs[i], errno);
            }
        }
    }
    /* The one valid range not yet scanned: MSI class 256..432.
     * Print OK lines only. */
    {
        int ok = 0;
        printf("QRTBENCH-DIAG irq scan (flags=0), 256..432 (MSI class):\n");
        for (intr = 256; intr < 433; intr++) {
            int id = InterruptAttach(intr, irq_diag_handler, NULL, 0, 0);
            if (id >= 0) {
                printf("QRTBENCH-DIAG  intr %d: OK (id %d)\n", intr, id);
                InterruptDetach(id);
                ok++;
            }
        }
        printf("QRTBENCH-DIAG  MSI scan: %d attachable of 177\n", ok);
    }
    /* InterruptAttachEvent takes a sigevent, no handler function:
     * if this succeeds where InterruptAttach fails, the handler
     * was the problem; if it also fails EINVAL, the number or the
     * process permission is. g_irq_event was already SIGEV_PULSE_INIT'd. */
    {
        int id = InterruptAttachEvent(RTC_IRQ, &g_irq_event,
                                      _NTO_INTR_FLAGS_TRK_MSK);
        if (id >= 0) {
            printf("QRTBENCH-DIAG  AttachEvent(8): OK (id %d)\n", id);
            InterruptDetach(id);
        } else {
            printf("QRTBENCH-DIAG  AttachEvent(8): errno %d\n", errno);
        }
    }
    /* InterruptAttachEvent(8) works but InterruptAttach(8, handler)
     * fails EINVAL for every number/flag — isolate whether it is the
     * handler pointer itself: try the real ISR handler with flags 0,
     * and the diag handler with a real comms area. */
    {
        static char area_buf[64];
        int id = InterruptAttach(RTC_IRQ, irq_handler, NULL, 0, 0);
        if (id >= 0) {
            printf("QRTBENCH-DIAG  Attach(8, real handler, flags=0): "
                   "OK (id %d)\n", id);
            InterruptDetach(id);
        } else {
            printf("QRTBENCH-DIAG  Attach(8, real handler, flags=0): "
                   "errno %d\n", errno);
        }
        id = InterruptAttach(RTC_IRQ, irq_diag_handler, area_buf,
                             sizeof(area_buf), 0);
        if (id >= 0) {
            printf("QRTBENCH-DIAG  Attach(8, diag handler, area): "
                   "OK (id %d)\n", id);
            InterruptDetach(id);
        } else {
            printf("QRTBENCH-DIAG  Attach(8, diag handler, area): "
                   "errno %d\n", errno);
        }
    }
}

static void *irq_worker(void *arg)
{
    irq_ctx_t *ctx = (irq_ctx_t *)arg;
    int chid = -1, coid = -1;
    struct _pulse pulse;
    uint64_t prev_wake = 0;
    int i;

    pin_cpu0();
    make_fifo(10);

    /* Port I/O needs I/O privilege (probe runs as root in the image). */
    if (ThreadCtl(_NTO_TCTL_IO, 0) != 0) {
        ctx->error = errno;
        snprintf(ctx->errmsg, sizeof(ctx->errmsg),
                 "ThreadCtl(_NTO_TCTL_IO) failed, errno %d", ctx->error);
        return NULL;
    }

    chid = ChannelCreate(0);
    if (chid < 0) {
        ctx->error = errno;
        snprintf(ctx->errmsg, sizeof(ctx->errmsg),
                 "ChannelCreate failed, errno %d", ctx->error);
        return NULL;
    }
    coid = ConnectAttach(ND_LOCAL_NODE, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid < 0) {
        ctx->error = errno;
        snprintf(ctx->errmsg, sizeof(ctx->errmsg),
                 "ConnectAttach failed, errno %d", ctx->error);
        goto cleanup;
    }
    SIGEV_PULSE_INIT(&g_irq_pulse_event, coid,
                     SIGEV_PULSE_PRIO_INHERIT, 1, 0);

    /* Note: a LAPIC-timer mechanism check was tried here and removed:
     * InterruptAttachEvent(0x80010000) fails EBUSY — procnto owns
     * the clock interrupt exclusively (pidin irq shows "--XC-") —
     * so the LAPIC cannot be used to test delivery. */

    /* Program the RTC before attaching: enable PIE, set the 128 Hz
     * rate (keeping the divider bits in register A), clear any pending
     * flag. */
    {
        uint8_t b = rtc_read(0x0B);
        rtc_write(0x0B, (uint8_t)(b | 0x40));
        uint8_t a = rtc_read(0x0A);
        rtc_write(0x0A, (uint8_t)((a & 0xF0) | RTC_RATE_SELECT));
        (void)rtc_read(0x0C);
    }

    /* Diagnostic: is the RTC actually ticking? Poll register C for
     * the periodic-interrupt flag (PF, bit 6). Reading C clears the
     * flag, so poll every 0.5 ms — a 128 Hz period is 7.8 ms, so a
     * ticking RTC is caught within a few polls. If PF never sets,
     * the RTC is not generating interrupts (programming/divider
     * problem); if PF sets but no pulse arrives, the IRQ is not
     * being delivered to the thread (routing/mask). */
    {
        int i, saw_pf = 0;
        for (i = 0; i < 200; i++) {
            uint8_t c = rtc_read(0x0C);
            if (c & 0x40) { saw_pf = 1; break; }
            {
                struct timespec ts = {0, 500000}; /* 0.5 ms */
                nanosleep(&ts, NULL);
            }
        }
        printf("QRTBENCH-DIAG rtc PF poll: %s after %d x 0.5 ms; "
               "regs A=0x%02x B=0x%02x\n",
               saw_pf ? "saw PF" : "no PF", i + 1,
               rtc_read(0x0A), rtc_read(0x0B));
    }

    /* Diagnostic: where is IRQ 8 blocked? Read the 8259 PIC mask
     * registers (master 0x21, slave 0xA1 — bit 0 of the slave is
     * IRQ 8) and, if the IOAPIC MMIO maps, redirection entry 8
     * (index 0x20 low / 0x21 high: vector bits 0-7, mask bit 16).
     * If the PIC shows IRQ 8 masked, the probe can unmask it
     * itself; if the IOAPIC entry is unprogrammed (vector 0) or
     * masked, the routing was never established for a driverless
     * IRQ and cannot be fixed from a benchmark. */
    {
        uint8_t master_imr = in8(0x21);
        uint8_t slave_imr = in8(0xA1);
        printf("QRTBENCH-DIAG pic IMR: master=0x%02x slave=0x%02x "
               "(slave bit0 = IRQ 8 mask)\n", master_imr, slave_imr);
        /* IMCR (ports 0x22 index / 0x23 data, index 0x70): bit 0
         * selects the interrupt routing — 0 = 8259 PIC mode,
         * 1 = symmetric I/O (APIC) mode. If the IMCR is in PIC mode
         * while the kernel programmed the IOAPIC, every ISA IRQ
         * (including RTC IRQ 8) goes to the fully-masked PICs and
         * never reaches the CPU — even with a correct, unmasked
         * IOAPIC entry. */
        {
            uint8_t imcr;
            out8(0x22, 0x70);
            imcr = in8(0x23);
            printf("QRTBENCH-DIAG IMCR: 0x%02x (bit0 0=PIC mode, "
                   "1=APIC mode)\n", imcr);
        }
        {
            void *ioapic = mmap_device_memory(NULL, 0x1000,
                    PROT_READ | PROT_WRITE | PROT_NOCACHE,
                    MAP_SHARED | MAP_PHYS, 0xFEC00000);
            if (ioapic == MAP_FAILED) {
                printf("QRTBENCH-DIAG ioapic mmap failed, errno %d\n",
                       errno);
            } else {
                volatile uint32_t *sel = (volatile uint32_t *)ioapic;
                volatile uint32_t *win =
                    (volatile uint32_t *)((char *)ioapic + 0x10);
                uint32_t lo, hi;
                *sel = 0x20; lo = *win;
                *sel = 0x21; hi = *win;
                printf("QRTBENCH-DIAG ioapic RTE8: lo=0x%08x "
                       "hi=0x%08x (vector=%u, masked=%u)\n",
                       lo, hi, lo & 0xFF, (lo >> 16) & 1u);
                munmap_device_memory(ioapic, 0x1000);
            }
        }
    }

    /* Event form, PULSE delivery: the kernel sends a pulse to this
     * thread's channel on each RTC interrupt. This is the same
     * mechanism the in-image drivers use (pidin irq shows
     * devc-ser8250 and devb-eide attached with =PULSE events).
     * The handler form (InterruptAttach) returns EINVAL in this
     * guest, and SIGEV_INTR + InterruptWait never woke (see the M5
     * header comment and irq_diag_scan()). */
    ctx->irq_id = InterruptAttachEvent(RTC_IRQ, &g_irq_pulse_event,
                                       _NTO_INTR_FLAGS_TRK_MSK);
    if (ctx->irq_id < 0) {
        ctx->error = errno;
        snprintf(ctx->errmsg, sizeof(ctx->errmsg),
                 "InterruptAttachEvent(IRQ %d) failed, errno %d",
                 RTC_IRQ, ctx->error);
        irq_diag_scan();
        goto cleanup;
    }
    /* Re-read RTE 8 after the attach: the kernel's unmask is
     * supposed to clear the mask bit. If it is still set, the
     * unmask never reached the IOAPIC and the IRQ cannot fire. */
    {
        void *ioapic = mmap_device_memory(NULL, 0x1000,
                PROT_READ | PROT_WRITE | PROT_NOCACHE,
                MAP_SHARED | MAP_PHYS, 0xFEC00000);
        if (ioapic != MAP_FAILED) {
            volatile uint32_t *sel = (volatile uint32_t *)ioapic;
            volatile uint32_t *win =
                (volatile uint32_t *)((char *)ioapic + 0x10);
            uint32_t lo;
            *sel = 0x20; lo = *win;
            printf("QRTBENCH-DIAG ioapic RTE8 after attach: "
                   "lo=0x%08x (vector=%u, masked=%u)\n",
                   lo, lo & 0xFF, (lo >> 16) & 1u);
            munmap_device_memory(ioapic, 0x1000);
        }
    }

    for (i = 0; i < ctx->iters; i++) {
        uint64_t to_ns = IRQ_RECV_TIMEOUT_NS;
        uint64_t t_wake;
        double iv;
        int rc;
        /* One-shot timeout on the next receive: a dead IRQ source
         * fails cleanly instead of hanging the run. */
        (void)TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL,
                           &to_ns, NULL);
        rc = MsgReceive(chid, &pulse, sizeof(pulse), NULL);
        if (rc < 0) {
            if (errno == ETIMEDOUT) {
                ctx->timeouts++;
                snprintf(ctx->errmsg, sizeof(ctx->errmsg),
                         "no RTC interrupt within 5 s (sample %d of %d)",
                         i, ctx->iters);
                ctx->error = ETIMEDOUT;
            } else {
                ctx->error = errno;
                snprintf(ctx->errmsg, sizeof(ctx->errmsg),
                         "MsgReceive failed, errno %d", ctx->error);
            }
            break;
        }
        t_wake = ClockCycles();
        /* Clear the RTC interrupt flag now: the IRQ line stays
         * asserted until register C is read, and the next pulse
         * would otherwise arrive immediately on the stale flag. */
        (void)rtc_read(0x0C);
        if (prev_wake != 0) {
            iv = cycles_to_us(t_wake - prev_wake);
            ctx->period[i - 1] = iv;
            ctx->jitter[i - 1] = iv - RTC_NOMINAL_PERIOD_US;
        }
        prev_wake = t_wake;
        ctx->collected++;
    }

cleanup:
    /* Stop the RTC source and detach, whatever happened above. */
    {
        uint8_t b = rtc_read(0x0B);
        rtc_write(0x0B, (uint8_t)(b & ~0x40));
        (void)rtc_read(0x0C);
    }
    if (ctx->irq_id >= 0)
        InterruptDetach(ctx->irq_id);
    if (coid >= 0)
        ConnectDetach(coid);
    if (chid >= 0)
        ChannelDestroy(chid);
    return NULL;
}

static void run_irq_scenario(int iters)
{
    irq_ctx_t ctx;
    pthread_t th;
    stats_t st, pst;
    uint64_t bins[HIST_BINS];
    double hist_min, hist_max;
    char extra[512];

    memset(&ctx, 0, sizeof(ctx));
    ctx.irq_id = -1;
    ctx.iters = iters;
    ctx.jitter = malloc(sizeof(double) *
                        (size_t)(iters > 1 ? iters - 1 : 1));
    ctx.period = malloc(sizeof(double) *
                        (size_t)(iters > 1 ? iters - 1 : 1));
    if (ctx.jitter == NULL || ctx.period == NULL) {
        emit_error("irq", "out of memory");
        free(ctx.jitter);
        free(ctx.period);
        return;
    }

    if (pthread_create(&th, NULL, irq_worker, &ctx) != 0) {
        emit_error("irq", "failed to create irq thread");
        free(ctx.jitter);
        free(ctx.period);
        return;
    }
    pthread_join(th, NULL);

    if (ctx.error != 0 || ctx.collected <= 1) {
        emit_error("irq",
                   ctx.errmsg[0] ? ctx.errmsg : "irq collection failed");
        free(ctx.jitter);
        free(ctx.period);
        return;
    }
    if (ctx.timeouts > 0) {
        /* A 5 s gap means the IRQ source died mid-run; a partial
         * result would look like a pass on broken data. */
        emit_error("irq", ctx.errmsg[0] ? ctx.errmsg :
                   "RTC interrupt stopped during collection");
        free(ctx.jitter);
        free(ctx.period);
        return;
    }

    /* Primary metric: wakeup jitter = each inter-wakeup interval
     * minus the nominal RTC period (collected-1 samples). Secondary:
     * the raw inter-wakeup periods. */
    compute_stats(ctx.jitter, (size_t)(ctx.collected - 1), -1.0, &st);
    compute_hist(ctx.jitter, (size_t)(ctx.collected - 1), st.min, st.max,
                 bins, &hist_min, &hist_max);
    if (ctx.collected > 1) {
        compute_stats(ctx.period, (size_t)(ctx.collected - 1), -1.0, &pst);
        snprintf(extra, sizeof(extra),
                 "\"rate_hz\":%d,\"nominal_period_us\":%.1f,"
                 "\"wakeup_period_min_us\":%.1f,"
                 "\"wakeup_period_mean_us\":%.1f,"
                 "\"wakeup_period_p50_us\":%.1f,"
                 "\"wakeup_period_p95_us\":%.1f,"
                 "\"wakeup_period_p99_us\":%.1f,"
                 "\"wakeup_period_max_us\":%.1f,"
                 "\"method\":\"attach-event+pulse\","
                 "\"wakeups\":%d,\"timeouts\":%d",
                 RTC_RATE_HZ, RTC_NOMINAL_PERIOD_US,
                 pst.min, pst.mean, pst.p50, pst.p95, pst.p99, pst.max,
                 ctx.collected, ctx.timeouts);
    } else {
        snprintf(extra, sizeof(extra),
                 "\"rate_hz\":%d,\"nominal_period_us\":%.1f,"
                 "\"method\":\"attach-event+pulse\","
                 "\"wakeups\":%d,\"timeouts\":%d",
                 RTC_RATE_HZ, RTC_NOMINAL_PERIOD_US,
                 ctx.collected, ctx.timeouts);
    }
    emit_result_line("irq", ctx.collected - 1, &st, -1, hist_min, hist_max,
                     bins, extra);
    free(ctx.jitter);
    free(ctx.period);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

static void usage(void)
{
    printf("usage: probe [--scenarios timer,msg,priority,load,irq]\n"
           "             [--period-us N] [--iters N] [--trials N]\n"
           "             [--m4-iters N] [--irq-iters N] [--quick]\n");
}

int main(int argc, char **argv)
{
    char scenarios[256] = "timer,msg,priority,load";
    int period_us = DEFAULT_PERIOD_US;
    int iters = DEFAULT_ITERS;
    int m4_iters = DEFAULT_M4_ITERS;
    int trials = DEFAULT_TRIALS;
    int irq_iters = DEFAULT_IRQ_ITERS;
    int i;
    sigset_t block;

    setvbuf(stdout, NULL, _IONBF, 0);

    for (i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--scenarios=", 12) == 0) {
            strncpy(scenarios, argv[i] + 12, sizeof(scenarios) - 1);
            scenarios[sizeof(scenarios) - 1] = '\0';
        } else if (strncmp(argv[i], "--period-us=", 12) == 0) {
            period_us = atoi(argv[i] + 12);
        } else if (strncmp(argv[i], "--iters=", 8) == 0) {
            iters = atoi(argv[i] + 8);
        } else if (strncmp(argv[i], "--m4-iters=", 11) == 0) {
            m4_iters = atoi(argv[i] + 11);
        } else if (strncmp(argv[i], "--irq-iters=", 12) == 0) {
            irq_iters = atoi(argv[i] + 12);
        } else if (strncmp(argv[i], "--trials=", 9) == 0) {
            trials = atoi(argv[i] + 9);
        } else if (strcmp(argv[i], "--quick") == 0) {
            iters = 2000;
            m4_iters = 2000;
            trials = 5;
            irq_iters = 500;
        } else if (strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else {
            fprintf(stderr, "probe: unknown option %s\n", argv[i]);
            usage();
            return 2;
        }
    }
    if (period_us <= 0) period_us = DEFAULT_PERIOD_US;
    if (iters <= 0) iters = DEFAULT_ITERS;
    if (m4_iters <= 0) m4_iters = DEFAULT_M4_ITERS;
    if (trials <= 0) trials = DEFAULT_TRIALS;
    if (irq_iters <= 0) irq_iters = DEFAULT_IRQ_ITERS;

    /* Block the timer signal in all threads; the timer worker uses sigwait. */
    sigemptyset(&block);
    sigaddset(&block, TIMER_SIGNAL);
    pthread_sigmask(SIG_BLOCK, &block, NULL);

    g_cycles_per_sec = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (g_cycles_per_sec == 0)
        g_cycles_per_sec = 1000000000ULL; /* fallback: never divide by 0 */

    /* SCHED_FIFO self-test on the main thread: set FIFO prio 10, verify
     * it sticks, then restore the original scheduling. This tells us
     * whether the worker threads' make_fifo() calls can actually work. */
    {
        int old_pol;
        struct sched_param old_sp, tsp;
        int rc;
        memset(&old_sp, 0, sizeof(old_sp));
        pthread_getschedparam(pthread_self(), &old_pol, &old_sp);
        memset(&tsp, 0, sizeof(tsp));
        tsp.sched_priority = 10;
        rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &tsp);
        if (rc == 0) {
            int p2;
            struct sched_param s2;
            memset(&s2, 0, sizeof(s2));
            pthread_getschedparam(pthread_self(), &p2, &s2);
            g_sched_fifo_ok =
                (p2 == SCHED_FIFO && s2.sched_priority == 10) ? 1 : 0;
            g_sched_errno = 0;
            pthread_setschedparam(pthread_self(), old_pol, &old_sp);
        } else {
            g_sched_fifo_ok = 0;
            g_sched_errno = rc;
        }
    }

    emit_env();

    if (strstr(scenarios, "timer") != NULL) {
        printf("QRTBENCH timer: period %d us, %d iterations\n",
               period_us, iters);
        run_timer_scenario("timer", iters, period_us, NULL, 0, 0, 0);
    }
    if (strstr(scenarios, "msg") != NULL) {
        printf("QRTBENCH msg: %d round trips\n", iters);
        run_msg_scenario(iters);
    }
    if (strstr(scenarios, "priority") != NULL) {
        printf("QRTBENCH priority: %d trials per mutex type\n", trials);
        run_priority_scenario(trials);
    }
    if (strstr(scenarios, "load") != NULL) {
        volatile sig_atomic_t stop = 0;
        printf("QRTBENCH load_low: timer %d us x %d under low-prio load\n",
               period_us, m4_iters);
        run_timer_scenario("load_low", m4_iters, period_us,
                           &stop, 5, 900, 100);
        stop = 0;
        printf("QRTBENCH load_high: timer %d us x %d under high-prio load\n",
               period_us, m4_iters);
        run_timer_scenario("load_high", m4_iters, period_us,
                           &stop, 15, 500, 500);
    }
    if (strstr(scenarios, "irq") != NULL) {
        printf("QRTBENCH irq: RTC periodic interrupt %d Hz, %d samples\n",
               RTC_RATE_HZ, irq_iters);
        run_irq_scenario(irq_iters);
    }

    printf("QRTBENCH-DONE\n");
    fflush(stdout);
    return 0;
}
