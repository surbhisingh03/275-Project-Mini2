// Helpers shared by the test and benchmark programs.
//
// Fault injection, so the same command works on one laptop or three:
//   --kill PE@MS[,PE@MS...]   that PE kills itself (kill -9) MS ms after start
//   --cut PE@MS:DUR           that PE drops all network traffic for DUR ms
//                             (as if its cable was pulled), then reconnects
//   --pause PE@MS:DUR         that PE is frozen (SIGSTOP) for DUR ms, then SIGCONT
#pragma once

#include "pgas.h"

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

static double T0;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    printf("[PE %d %7.3f s] %s\n", pgas_my_pe(), pgas_wtime() - T0, msg);
    fflush(stdout);
}

static void die_if(int err, const char *what) {
    if (!err) return;
    fprintf(stderr, "PE %d: %s failed: %s (%s)\n", pgas_my_pe(), what, pgas_errname(err), pgas_errmsg(err));
    exit(1);
}

// a barrier that tolerates one view change (a PE was removed meanwhile)
static int barrier() {
    int err = pgas_barrier_all();
    for (int i = 0; i < 64 && err == PGAS_ERR_VIEW_CHANGED; i++) err = pgas_barrier_all();
    return err;
}

struct Fault {
    int pe, at_ms, dur_ms;
};
static std::vector<Fault> kills, cuts, pauses;

static std::vector<Fault> parse_faults(const char *s, bool with_dur) {
    std::vector<Fault> out;
    std::string str = s;
    size_t pos = 0;
    while (pos < str.size()) {
        size_t end = str.find(',', pos);
        std::string one = str.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        Fault f{-1, 0, 0};
        if (with_dur) sscanf(one.c_str(), "%d@%d:%d", &f.pe, &f.at_ms, &f.dur_ms);
        else sscanf(one.c_str(), "%d@%d", &f.pe, &f.at_ms);
        if (f.pe >= 0) out.push_back(f);
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    return out;
}

// Remove --kill/--cut/--pause from argv (returns the new argc)
static int take_fault_args(int argc, char **argv) {
    int out = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--kill") && i + 1 < argc) kills = parse_faults(argv[++i], false);
        else if (!strcmp(argv[i], "--cut") && i + 1 < argc) cuts = parse_faults(argv[++i], true);
        else if (!strcmp(argv[i], "--pause") && i + 1 < argc) pauses = parse_faults(argv[++i], true);
        else argv[out++] = argv[i];
    }
    return out;
}

// killed or cut off PEs don't do work in the tests
static inline bool is_victim(int pe) {
    for (auto &f : kills)
        if (f.pe == pe) return true;
    for (auto &f : cuts)
        if (f.pe == pe) return true;
    return false;
}

// start the faults that apply to this PE; call right after pgas_init
static void arm_faults() {
    int me = pgas_my_pe();
    for (auto f : kills) {
        if (f.pe != me) continue;
        std::thread([f] {
            usleep(f.at_ms * 1000);
            say("*** simulated crash: kill -9 myself now ***");
            raise(SIGKILL);
        }).detach();
    }
    for (auto f : cuts) {
        if (f.pe != me) continue;
        std::thread([f] {
            usleep(f.at_ms * 1000);
            say("*** simulated cable pull for %d ms ***", f.dur_ms);
            raise(SIGUSR1);
            usleep(f.dur_ms * 1000);
            say("*** cable plugged back in ***");
            raise(SIGUSR1);
        }).detach();
    }
    for (auto f : pauses) {
        if (f.pe != me) continue;
        pid_t parent = getpid();
        if (fork() == 0) {      // a child freezes and thaws us
            usleep(f.at_ms * 1000);
            fprintf(stdout, "[PE %d] *** freezing this process (SIGSTOP) for %d ms ***\n", me, f.dur_ms);
            fflush(stdout);
            kill(parent, SIGSTOP);
            usleep(f.dur_ms * 1000);
            fprintf(stdout, "[PE %d] *** resuming it (SIGCONT) ***\n", me);
            fflush(stdout);
            kill(parent, SIGCONT);
            _exit(0);
        }
    }
}

static void init_or_die(int argc, char **argv, int *new_argc) {
    T0 = pgas_wtime();
    *new_argc = take_fault_args(argc, argv);
    int err = pgas_init(NULL);
    if (err) {
        fprintf(stderr, "pgas_init failed: %s (%s)\n", pgas_errname(err), pgas_errmsg(err));
        exit(2);
    }
    T0 = pgas_wtime();
    arm_faults();
}

// Sum one number from every live PE; the result is valid on the lowest live
// PE (returned true there). Uses a slot per PE on that PE.
static inline bool gather_sum(int64_t *slots, int64_t mine, int64_t *total) {
    int me = pgas_my_pe(), n = pgas_n_pes();
    int reporter = pgas_coordinator();
    int64_t v = mine;
    die_if(pgas_put(&slots[me], &v, 8, reporter), "put result");
    die_if(barrier(), "barrier");
    if (me != pgas_coordinator()) return false;
    *total = 0;
    for (int pe = 0; pe < n; pe++)
        if (pgas_is_alive(pe)) *total += slots[pe];
    return true;
}
