#!/usr/bin/env python3
"""
gen_workloads.py - regenerate the Part 4 test workloads (fixed seeds, so the
files are identical every time and every policy is tested on the SAME input).

  workloads/small/     3 stores x 8 orders   quick sanity run, rarely contends
  workloads/large/     4 stores x 40 orders  heavy load, 25% dock-first crews
  workloads/deadlock/  4 stores x 10 orders  half the crews grab dock-first,
                       orders arrive together -> circular wait is very likely
  workloads/storeN.txt copy of small/ so the default `make run` works

Line format (see store.c):
  <delay_ms> <E|S> <forklifts> <docks> <dock_first> [bins=N] <item>:<qty> ...
Items are 0..199 to match `./init_inventory 200 500`.

Usage: python3 tests/gen_workloads.py   (run from the repo root)
"""
import os
import random

N_ITEMS = 200


def order_line(rng, delay, express, forklifts, docks, dock_first, bins, n_lines, max_qty):
    items = rng.sample(range(N_ITEMS), n_lines)
    parts = [str(delay), "E" if express else "S", str(forklifts), str(docks),
             str(dock_first)]
    if bins:
        parts.append(f"bins={bins}")
    parts += [f"{i}:{rng.randint(1, max_qty)}" for i in items]
    return " ".join(parts)


def write(path, header, lines):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(header)
        f.write("\n".join(lines) + "\n")


def small():
    for s in range(1, 4):
        rng = random.Random(1000 + s)
        lines = []
        for k in range(8):
            lines.append(order_line(rng, rng.randint(5, 30), rng.random() < 0.3,
                                    1, 1, 1 if (s == 2 and k % 4 == 3) else 0,
                                    rng.randint(0, 1), rng.randint(1, 3), 5))
        hdr = (f"# SMALL workload, store {s}: 8 light orders (1 forklift, 1 dock,\n"
               f"# 0-1 bins). Only a couple of dock-first crews -> little contention.\n")
        write(f"workloads/small/store{s}.txt", hdr, lines)
        write(f"workloads/store{s}.txt", hdr, lines)


def large():
    for s in range(1, 5):
        rng = random.Random(2000 + s)
        lines = []
        for _ in range(40):
            lines.append(order_line(rng, rng.randint(2, 25), rng.random() < 0.3,
                                    1, 1, 1 if rng.random() < 0.25 else 0,
                                    rng.randint(1, 2), rng.randint(2, 6), 8))
        hdr = (f"# LARGE workload, store {s}: 40 orders, 2-6 line items each,\n"
               f"# 1 forklift + 1 dock + 1-2 bins, ~25% dock-first crews, 30% express.\n")
        write(f"workloads/large/store{s}.txt", hdr, lines)


def deadlock():
    for s in range(1, 5):
        rng = random.Random(3000 + s)
        dock_first = 1 if s % 2 == 0 else 0     # stores 2 & 4 = dock-first crews
        lines = []
        for k in range(10):
            delay = 1 if k == 0 else rng.randint(1, 6)
            lines.append(order_line(rng, delay, rng.random() < 0.3, 1, 1,
                                    dock_first, 1, rng.randint(1, 3), 4))
        crew = "DOCK-FIRST (dock -> bin -> forklift)" if dock_first \
            else "NORMAL (forklift -> bin -> dock)"
        hdr = (f"# DEADLOCK-PRONE workload, store {s}: every order needs 1 forklift,\n"
               f"# 1 dock and 1 bin. This store's crews are {crew}.\n"
               f"# Stores 1&3 vs 2&4 grab in opposite orders and arrive together, so\n"
               f"# with 2 forklifts / 2 docks / 3 bins a circular wait is very likely.\n")
        write(f"workloads/deadlock/store{s}.txt", hdr, lines)


if __name__ == "__main__":
    small()
    large()
    deadlock()
    print("wrote workloads/{small,large,deadlock}/ and workloads/store1-3.txt")
