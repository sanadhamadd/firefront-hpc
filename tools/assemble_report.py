"""Put the report sections from docs/ together into docs/final/report.md and .html.
Run from the repository root: python tools/assemble_report.py [e8b_paragraph_file]
Needs the markdown package. The PDF is printed from report.html with a browser (A4)."""
import re
import sys
from pathlib import Path

import markdown

D = Path("docs")
OUT = D / "final"
OUT.mkdir(exist_ok=True)


def read(name):
    return (D / name).read_text()


def clean(text):
    text = re.sub(r"<!--.*?-->", "", text, flags=re.S)
    keep = []
    for line in text.split("\n"):
        if line.startswith("# ") or line.startswith("Draft by") or line.startswith("Draft for"):
            continue
        if line.strip() == "---":
            continue
        keep.append(line)
    return "\n".join(keep)


def figures(text):
    # *Place Figure N here...:* `path`. **Caption.** text  ->  image + caption
    def fig(m):
        path, cap = m.group(1), m.group(2).strip()
        return f'<figure><img src="../../{path}"><figcaption>{cap}</figcaption></figure>'
    text = re.sub(r"^\*Place Figure[^*]*\*\s*`([^`]+)`\.?\s*\*\*Caption\.\*\*\s*(.*)$", fig, text, flags=re.M)
    text = re.sub(r"^\*Place Figure[^*]*\*\s*`([^`]+)`\.?\s*$", lambda m: f'<figure><img src="../../{m.group(1)}"></figure>', text, flags=re.M)
    text = re.sub(r"!\[([^\]]*)\]\(\.\./results/", r"![\1](../../results/", text)
    return text


a = read("alicia_report_sections_1_2_4.md")
s12 = a[a.index("## 1. Problem"):a.index("## 4. Experimental")]
s4 = a[a.index("## 4. Experimental"):]
s12 = re.sub(r"\n\*Place Figure 2 here \(optional[^\n]*\n", "\n", s12)
s4 = re.sub(r"\n\*Update the E9 and E10 rows.*?\*\n", "\n", s4)
s4 = s4.replace("| E9 | Profiling | application and MPI timers in every run; `perf stat` where available | — |",
                "| E8b | Load balancing | `--rebalance 25` vs fixed strips and blocks, with `--skip-tiles 32`, 8–32 ranks, 1 and 2 nodes | 1 |\n"
                "| E9 | Profiling | application and MPI timers in every run; `perf stat` attempted (not available on the nodes) | — |")
s4 = s4.replace("| E10 | Additional technology | GPU (CUDA, OpenACC) vs best 32-core CPU run | 3 |",
                "| E10 | Additional technology | OpenACC on 32 CPU cores vs best 32-core CPU run; CUDA built but not timed | 3 |")

s3 = read("sanad_section3_hpc_implementation.md")
s3 = s3[s3.index("## 3. HPC"):]

s5 = read("alejandro_section5_results.md")
s5 = s5.replace("This suggests that memory bandwidth was not the main bottleneck in these runs.",
                "Throughput therefore does not depend on whether the grid fits in cache, so the kernel is not limited by memory bandwidth at 32 cores; we could not confirm this with hardware counters because `perf` was not available on the nodes (job 43105).")

s67 = read("e7-e9-report-draft.md")
s67 = s67[s67.index("## 6."):]

e8 = read("alicia_section7_e8.md")
e8 = e8[e8.index("**Second optimisation"):e8.index("*Optional second figure")]
e8 = e8.replace("the cell update is limited by computation, yet", "throughput does not depend on the grid size, yet")
e8b_default = ("**Third optimisation: load balancing (E8b).** To give back what the imbalance takes, `--rebalance K` "
               "moves the strip boundaries every K steps. Each rank counts the work of every row (1 for a computed tile, "
               "0.02 for a skipped one); rank 0 cuts the rows into strips of equal work and, if the busiest rank has more "
               "than 5 % above the average, the rows that change owner move in one `MPI_Alltoallv` together with their fuel "
               "and elevation. The result stays bit for bit the same (tests on 2–8 ranks, and the E1 problem on 8 ranks).")
e8b = Path(sys.argv[1]).read_text().strip() if len(sys.argv) > 1 else e8b_default + " It was not measured on the cluster before the deadline."
e8 = e8.replace("The next step would be to balance the burning tiles over the ranks, e.g. fewer ranks with more threads each, because the OpenMP tile loop already hands out tiles dynamically.",
                "") + "\n" + e8b + "\n"

s8 = read("rodrigo_section8.md")
s8 = s8[s8.index("## 8."):]
s8 = s8.replace("The two Ada GPUs were already taken; the CUDA build (job 36548) is queued until 26 Nov, so the CUDA row is not filled.",
                "The CUDA version is written with the same checksum gate, but it never ran on the cluster: the two Ada GPUs were taken while job 36548 waited, and the build through the course container (`cuda-exec`, merged on 15 Dec) came after our results freeze. Hypothesis 5 is therefore not tested.")
s8 = s8.replace("If the GPU queue does not run, OpenACC on 32 cores is the fallback, compared with the OpenMP row below.",
                "Because the GPU queue did not run our CUDA job, OpenACC on 32 cores is the measured fallback.")
s8 = s8.replace("Figures: `results/figures/e10_time.png` and `results/figures/e10_speedup.png`.", "")

s9 = """## 9. Conclusions

One C code base runs serial, OpenMP, MPI, hybrid and GPU builds, and every timed run reproduced the serial checksum (`0xb8683c550fa95bd6`). On one node, 32 MPI ranks in blocks were the fastest dense version (2.62 s, 31× the serial 81.95 s); OpenMP reached 25× and the hybrid split 30×.

**Hypotheses.** (1) *Memory bandwidth limits thread scaling:* **not supported** — throughput stays at 7,800–8,200 million updates per second from 2048² to 16384² (E6), below the STREAM bound; hardware counters could not confirm it (`perf` was not available). (2) *Strips beat blocks:* **refuted** — blocks were slightly faster at every rank count (E5). (3) *Overlap gains little without forced progress:* **partly supported** — 6–14 % on two nodes, −5 % to +5 % on one (E7). (4) *Skipping inactive tiles gives the largest speed-up:* **supported** — 60× on one core, 0.147 s on 32 ranks (E8). Load balancing evened the work (imbalance 2.45 → 1.32 at 32 ranks) but cost more than it saved on our 0.1-s runs (E8b). (5) *The GPU wins only if the grid stays resident:* **not tested** — the CUDA build was not timed (§8).

**Bottlenecks.** Two limits remain: the halo exchange between nodes over TCP (efficiency 0.47–0.60 on two nodes) and, once tile skipping removes most of the work, load imbalance (up to 3.2). Overlap addresses the first only partly; `--rebalance` removes most of the second, but only pays when runs are long compared with one row migration (§7). For larger studies, the right layout is one simulation per node and many independent simulations across nodes (EuroHPC plan).
"""

head = """# FireFront-HPC: parallel wildfire spread simulation

**Group 01 · Part 2 final report** — Sanad Hamad, Alejandro Serrano Sánchez, Alicia Mueller Reglero, Khadeja Nehad Adel Youssef Abdelazeem, Rodrigo Martínez Casau

Repository: https://github.com/sanadhamadd/firefront-hpc (tag `v1.0-final`). Every number below comes from `results/tables/`; `REPRODUCE.md` lists the commands, modules and job scripts.
"""

eu = read("eurohpc_scale_up_plan.md")
eu = eu[eu.index("## EuroHPC scale-up plan"):]
eu = eu.replace("\n**One line for slide 5:**", "\n**Summary:**")

repro = """## Reproducibility

Clone the repository at tag `v1.0-final` and follow `REPRODUCE.md`: section 0 is a one-minute local check (`make test`, `make test-mpi`), section 3 the cluster build and correctness gate, section 5 one entry per experiment (E1–E10, E8b) with its job scripts, and section 6 rebuilds every table and figure from the committed logs in `results/raw/`. Each `RESULT` line records the commit, compiler, ranks, threads, timers and checksum of the run.
"""

parts = [head, s12, s3, s4, s5, s67, e8, s8, s9, '<div class="pb"></div>\n\n' + eu, repro]
md = head + "\n\n" + "\n\n".join(figures(clean(p)) for p in parts[1:])
md = re.sub(r"\n{3,}", "\n\n", md)
(OUT / "report.md").write_text(md)

css = """
@page { size: A4; margin: 16mm 15mm; }
body { font-family: "Helvetica Neue", Arial, sans-serif; font-size: 9.1pt; line-height: 1.26; color: #111; }
h1 { font-size: 16pt; margin: 0 0 4pt; } h2 { font-size: 12pt; margin: 10pt 0 3pt; border-bottom: 1px solid #bbb; }
p { margin: 3pt 0 5pt; text-align: justify; } ul, ol { margin: 2pt 0 5pt 14pt; padding-left: 4pt; }
table { border-collapse: collapse; font-size: 8.2pt; margin: 4pt 0 6pt; width: 100%; }
th, td { border: 1px solid #ccc; padding: 1.5pt 4pt; vertical-align: top; } th { background: #f0f0f0; }
code { font-family: Menlo, monospace; font-size: 8.4pt; }
figure { margin: 5pt auto; text-align: center; break-inside: avoid; }
img { max-width: 62%; max-height: 50mm; }
figcaption { font-size: 8.2pt; color: #333; text-align: left; margin-top: 2pt; }
.pb { break-before: page; }
"""
body = markdown.markdown(md, extensions=["tables", "fenced_code"])
n = 0
def number(m):
    global n
    n += 1
    return f"<figcaption><b>Figure {n}.</b> "
body = re.sub(r"<figcaption>", number, body)
(OUT / "report.html").write_text(f"<!DOCTYPE html><html><head><meta charset='utf-8'><title>Group01_Part2_Final</title><style>{css}</style></head><body>{body}</body></html>")
print(len(md.split()), "words")

# Section 5 numbers its two figures E2/E4 in text; renumber everything in reading order
h = (OUT / "report.html").read_text()
h = h.replace("<b>Figure 3.</b>", "<b>Figure 5.</b>").replace("Figure E2", "Figure 3").replace("Figure E4", "Figure 4")
(OUT / "report.html").write_text(h)
m = (OUT / "report.md").read_text().replace("Figure E2", "Figure 3").replace("Figure E4", "Figure 4")
(OUT / "report.md").write_text(m)
