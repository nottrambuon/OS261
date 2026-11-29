#!/usr/bin/env python3
"""Draw a CPU/DMA Gantt chart (TikZ) from the output of ./os

Usage:
    ./os os_dma_demo > out.txt
    python3 tools/dma_gantt.py out.txt > gantt.tex     # \\input{gantt} in the report

One row per CPU plus one row for the DMA co-processor. A CPU bar spans
from "Dispatched process" to "Put process" / "has finished". The DMA bar
spans from "[DMA Co-Processor] Processing" to the IRQ line of the same
PID. Markers show where dma_memcpy was queued, where the IRQ fired and
where the process read memory back.
"""
import re
import sys

COLORS = ["blue", "green!60!black", "orange!90!black", "violet", "teal", "red!70!black"]


def parse(lines):
    slot = 0
    running = {}                # cpu -> (pid, start slot)
    bars = []                   # (cpu, pid, start, end)
    dma = []                    # (pid, start, end)
    dma_start = {}              # pid -> slot
    queued, irqs, reads, blocked = [], [], [], []
    cpu_of = {}                 # pid -> cpu currently running it
    last = 0
    for line in lines:
        m = re.match(r"Time slot\s+(\d+)", line)
        if m:
            slot = int(m.group(1))
            last = max(last, slot)
            continue
        m = re.search(r"CPU (\d+): Dispatched process\s+(\d+)", line)
        if m:
            cpu, pid = int(m.group(1)), int(m.group(2))
            running[cpu] = (pid, slot)
            cpu_of[pid] = cpu
            continue
        m = re.search(r"CPU (\d+): (?:Put process\s+(\d+)|Processed\s+(\d+) has finished)", line)
        if m:
            cpu = int(m.group(1))
            if cpu in running:
                pid, start = running.pop(cpu)
                bars.append((cpu, pid, start, max(slot, start + 1)))
            continue
        m = re.search(r"\[CPU -> DMA\] PID (\d+) queued", line)
        if m:
            pid = int(m.group(1))
            queued.append((pid, cpu_of.get(pid, 0), slot))
            continue
        m = re.search(r"\[DMA Co-Processor\] Processing async transfer for PID (\d+).*\((\d+) bytes\)", line)
        if m:
            dma_start.setdefault(int(m.group(1)), (slot, int(m.group(2))))
            continue
        m = re.search(r"\[DMA IRQ\] PID (\d+) chunk done, 0 chunk", line)
        if m:
            pid = int(m.group(1))
            start, nbytes = dma_start.pop(pid, (slot, 0))
            dma.append((pid, start, slot + 1, nbytes))
            irqs.append((pid, slot + 1))
            continue
        m = re.search(r"CPU (\d+): Process\s+(\d+) blocked until DMA IRQ", line)
        if m:
            blocked.append((int(m.group(2)), int(m.group(1)), slot))
            continue
        m = re.search(r"PID (\d+): read region (\d+) offset (\d+) -> (\d+)", line)
        if m:
            pid = int(m.group(1))
            reads.append((pid, cpu_of.get(pid, 0), slot, m.group(4)))
    return bars, dma, queued, irqs, reads, blocked, last + 1


def tikz(bars, dma, queued, irqs, reads, blocked, end):
    cpus = sorted({b[0] for b in bars})
    gap = 1.5                                   # vertical distance between rows
    base = {cpu: (len(cpus) - i) * gap for i, cpu in enumerate(cpus)}   # CPU 0 on top, DMA at 0
    color = {}
    for _, pid, _, _ in sorted(bars, key=lambda b: b[1]):
        color.setdefault(pid, COLORS[len(color) % len(COLORS)])
    top = len(cpus) * gap + 1.0
    out = []
    out.append(r"\begin{tikzpicture}[x=0.95cm, y=0.75cm, font=\small]")
    out.append(r"  \foreach \x in {0,...,%d} { \draw[black!12] (\x,-0.3) -- (\x,%.1f); }" % (end, top))
    out.append(r"  \draw[->] (0,-0.3) -- (%.1f,-0.3) node[right] {slot};" % (end + 0.5))
    out.append(r"  \foreach \x in {0,...,%d} { \draw (\x,-0.3) -- (\x,-0.42) node[below] {\x}; }" % end)
    for cpu, b in base.items():
        out.append(r"  \node[left] at (-0.1,%.2f) {\textbf{CPU %d}};" % (b + 0.3, cpu))
    out.append(r"  \node[left] at (-0.1,0.3) {\textbf{DMA}};")
    for cpu, pid, s, e in bars:
        c = color[pid]
        b = base[cpu]
        out.append(r"  \filldraw[fill=%s!25, draw=%s] (%d,%.2f) rectangle (%d,%.2f);" % (c, c, s, b, e, b + 0.6))
        out.append(r"  \node at (%.2f,%.2f) {P%d};" % ((s + e) / 2, b + 0.3, pid))
    for pid, s, e, nbytes in dma:
        c = color.get(pid, "orange")
        out.append(r"  \filldraw[fill=%s!45, draw=%s] (%d,0) rectangle (%d,0.6);" % (c, c, s, e))
        out.append(r"  \node[font=\scriptsize] at (%.2f,0.3) {%d B};" % ((s + e) / 2, nbytes))
    for pid, cpu, s in queued:
        x = s + 0.2
        out.append(r"  \draw[->, thick, red!75!black] (%.2f,%.2f) -- (%.2f,0.6);" % (x, base[cpu], x))
        out.append(r"  \node[above, red!75!black, font=\scriptsize] at (%.2f,%.2f) {dma\_memcpy};" % (x, base[cpu] + 0.6))
    for pid, s in irqs:
        cpu = next((c for p, c, _ in queued if p == pid), cpus[-1])
        out.append(r"  \draw[->, thick, dashed, red!75!black] (%.2f,0.6) -- (%.2f,%.2f);" % (s - 0.1, s - 0.1, base[cpu]))
        out.append(r"  \node[right, red!75!black, font=\scriptsize\bfseries] at (%.2f,0.9) {IRQ};" % (s - 0.1))
    for pid, cpu, s in blocked:
        out.append(r"  \node[above, font=\scriptsize] at (%.2f,%.2f) {chờ IRQ};" % (s + 0.5, base[cpu] + 0.6))
    for pid, cpu, s, val in reads:
        out.append(r"  \node[above, blue!60!black, font=\scriptsize] at (%.2f,%.2f) {read $\to$ %s};"
                   % (s + 0.5, base[cpu] + 0.6, val))
    out.append(r"\end{tikzpicture}")
    return "\n".join(out)


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(1)
    with open(sys.argv[1]) as f:
        print(tikz(*parse(f.readlines())))


if __name__ == "__main__":
    main()
