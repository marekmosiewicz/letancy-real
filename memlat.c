/*
 * memlat.c — opóźnienie pamięci i prawo Little'a w praktyce
 *
 * Kompilacja:  gcc -O2 -pthread -o memlat memlat.c
 * Działa na Linuksie i macOS (na macOS: xcode-select --install, potem to samo).
 * Użycie:      ./memlat [MB] [-n]
 *              MB  – rozmiar bufora testowego (domyślnie 1024)
 *              -n  – bez huge pages (zobaczysz koszt chybień w TLB)
 *
 * Bufor jest podzielony na linie po 64 B. W pierwszych 8 bajtach każdej linii
 * zapisany jest indeks następnej linii, a kolejność linii jest losowym cyklem.
 * Odczyt "p = buf[p]" jest więc zależny od poprzedniego: to czysty pointer chasing.
 *
 * Test 1: opóźnienie w funkcji rozmiaru danych (L1 -> L2 -> L3 -> DRAM).
 * Test 2: K niezależnych łańcuchów w jednym wątku = K żądań w locie.
 * Test 3: wiele wątków, każdy z K łańcuchami = przepustowość całego systemu.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/mman.h>

#define LINE    64
#define STRIDE  (LINE / sizeof(uint64_t))   /* 8 słów 64-bitowych na linię */
#define MAXK    64
#define HUGE_SZ (2UL << 20)

static uint64_t *buf;      /* bufor testowy */
static uint64_t *order;    /* kolejność linii w cyklu */
static size_t    built_n;  /* długość aktualnie zbudowanego cyklu */

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static uint64_t rng = 88172645463325252ULL;
static uint64_t xorshift(void)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return rng;
}

/* Losowy cykl przez pierwsze n linii bufora (tasowanie Fishera-Yatesa). */
static void build_chain(size_t n)
{
    if (built_n == n)
        return;
    for (size_t i = 0; i < n; i++)
        order[i] = i;
    for (size_t i = n - 1; i > 0; i--) {
        size_t j = xorshift() % (i + 1);
        uint64_t t = order[i]; order[i] = order[j]; order[j] = t;
    }
    for (size_t i = 0; i < n; i++)
        buf[order[i] * STRIDE] = order[(i + 1) % n] * STRIDE;
    built_n = n;
}

/* K niezależnych łańcuchów, każdy po steps kroków. */
static uint64_t chase(const uint64_t *start, int k, size_t steps)
{
    const uint64_t *b = buf;
    if (k == 1) {                       /* osobna ścieżka: p w rejestrze */
        uint64_t p = start[0];
        for (size_t s = 0; s < steps; s++)
            p = b[p];
        return p;
    }
    uint64_t pos[MAXK];
    memcpy(pos, start, k * sizeof *pos);
    for (size_t s = 0; s < steps; s++)
        for (int i = 0; i < k; i++)
            pos[i] = b[pos[i]];         /* łańcuchy nie zależą od siebie */
    uint64_t x = 0;
    for (int i = 0; i < k; i++)
        x += pos[i];
    return x;
}

/* Punkty startowe rozłożone równo wzdłuż cyklu, żeby łańcuchy się nie dublowały. */
static void starts(uint64_t *out, int count, int offset, int total)
{
    for (int i = 0; i < count; i++)
        out[i] = order[(size_t)(offset + i) * built_n / total] * STRIDE;
}

struct targ {
    int k;
    size_t steps;
    uint64_t start[MAXK];
    uint64_t result;
    double secs;
};

/* Prosta bariera (macOS nie ma pthread_barrier_t). */
static pthread_mutex_t bar_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  bar_cv  = PTHREAD_COND_INITIALIZER;
static int bar_count, bar_total, bar_gen;

static void barrier_init(int n) { bar_count = 0; bar_total = n; }
static void barrier_wait(void)
{
    pthread_mutex_lock(&bar_mtx);
    int gen = bar_gen;
    if (++bar_count == bar_total) {
        bar_count = 0;
        bar_gen++;
        pthread_cond_broadcast(&bar_cv);
    } else {
        while (gen == bar_gen)
            pthread_cond_wait(&bar_cv, &bar_mtx);
    }
    pthread_mutex_unlock(&bar_mtx);
}

static void *worker(void *a)
{
    struct targ *t = a;
    barrier_wait();
    double t0 = now();
    t->result = chase(t->start, t->k, t->steps);
    t->secs = now() - t0;
    return NULL;
}

/* Zwraca łączną liczbę milionów odczytów na sekundę dla nthr wątków po k łańcuchów. */
static double run_threads(int nthr, int k, size_t acc_per_thread, uint64_t *sink)
{
    pthread_t *th = calloc(nthr, sizeof *th);
    struct targ *ta = calloc(nthr, sizeof *ta);
    barrier_init(nthr);
    for (int t = 0; t < nthr; t++) {
        ta[t].k = k;
        ta[t].steps = acc_per_thread / k;
        starts(ta[t].start, k, t * k, nthr * k);
        pthread_create(&th[t], NULL, worker, &ta[t]);
    }
    double worst = 0;
    for (int t = 0; t < nthr; t++) {
        pthread_join(th[t], NULL);
        *sink += ta[t].result;
        if (ta[t].secs > worst)
            worst = ta[t].secs;
    }
    double mps = (double)nthr * k * ta[0].steps / worst / 1e6;
    free(th); free(ta);
    return mps;
}

int main(int argc, char **argv)
{
    size_t mb = 1024;
    int huge = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-n")) huge = 0;
        else mb = strtoull(argv[i], NULL, 10);
    }
    size_t bytes = mb << 20;
    size_t nlines = bytes / LINE;

    /* mmap z zapasem, żeby wyrównać do 2 MB (warunek dla huge pages) */
    char *raw = mmap(NULL, bytes + HUGE_SZ, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) { perror("mmap"); return 1; }
    buf = (uint64_t *)(((uintptr_t)raw + HUGE_SZ - 1) & ~(HUGE_SZ - 1));
#ifdef MADV_HUGEPAGE
    madvise(buf, bytes, huge ? MADV_HUGEPAGE : MADV_NOHUGEPAGE);
#else
    huge = 0;                           /* np. macOS: brak huge pages przez madvise */
#endif
    memset(buf, 0, bytes);              /* dotknij wszystkie strony z góry */
    order = malloc(nlines * sizeof *order);
    if (!order) { perror("malloc"); return 1; }

    int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    uint64_t sink = 0;
    printf("Bufor: %zu MB, huge pages: %s, wątków sprzętowych: %d\n\n",
           mb, huge ? "tak (madvise)" : "nie", ncpu);

    /* ---- Test 1: opóźnienie w funkcji rozmiaru ---- */
    printf("== 1. Opóźnienie: jeden łańcuch zależnych odczytów ==\n");
    printf("%10s %12s %16s\n", "rozmiar", "ns/odczyt", "mln odczytów/s");
    for (size_t sz = 16 << 10; sz <= bytes; sz *= 2) {
        size_t n = sz / LINE;
        build_chain(n);
        uint64_t st = order[0] * STRIDE;
        sink += chase(&st, 1, n < 1000000 ? n : 1000000);   /* rozgrzewka */
        size_t steps = sz < (64UL << 20) ? 20000000 : 3000000;
        double t0 = now();
        sink += chase(&st, 1, steps);
        double dt = now() - t0;
        if (sz >= (1 << 20))
            printf("%7zu MB %12.1f %16.1f\n", sz >> 20, dt * 1e9 / steps, steps / dt / 1e6);
        else
            printf("%7zu KB %12.1f %16.1f\n", sz >> 10, dt * 1e9 / steps, steps / dt / 1e6);
    }

    /* ---- Test 2: K żądań w locie w jednym wątku ---- */
    build_chain(nlines);
    printf("\n== 2. Jeden wątek, K niezależnych łańcuchów (%zu MB) ==\n", mb);
    printf("%4s %18s %16s\n", "K", "ns/odczyt (efekt.)", "mln odczytów/s");
    int ks[] = { 1, 2, 4, 8, 16, 32, 64 };
    for (size_t i = 0; i < sizeof ks / sizeof *ks; i++) {
        int k = ks[i];
        uint64_t st[MAXK];
        starts(st, k, 0, k);
        size_t steps = 4000000 / k;
        double t0 = now();
        sink += chase(st, k, steps);
        double dt = now() - t0;
        printf("%4d %18.1f %16.1f\n", k, dt * 1e9 / (k * steps), k * steps / dt / 1e6);
    }

    /* ---- Test 3: wiele wątków ---- */
    printf("\n== 3. Wiele wątków: łączna przepustowość (mln odczytów/s) ==\n");
    printf("%7s %14s %14s\n", "wątki", "K=1 (zależne)", "K=16 (niezal.)");
    for (int t = 1; ; t *= 2) {
        if (t > ncpu) t = ncpu;
        double a = run_threads(t, 1, 2000000, &sink);
        double b = run_threads(t, 16, 2000000, &sink);
        printf("%7d %14.1f %14.1f\n", t, a, b);
        if (t == ncpu) break;
    }

    printf("\n(suma kontrolna: %llu)\n", (unsigned long long)sink);
    return 0;
}