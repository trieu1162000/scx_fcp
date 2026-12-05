#!/usr/bin/env python3
"""Render the current paper TikZ figures to SVG for the project page."""
from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

SITE = Path(__file__).resolve().parent
PAPER = SITE.parent / "scx_fcp_paper"
BUILD = SITE / ".figbuild"
OUT = SITE / "assets" / "figures"

PREAMBLE = r"""
\documentclass[border=12pt]{standalone}
\usepackage{amsmath,amssymb}
\usepackage{booktabs,multirow,tabularx,enumitem,placeins,algorithm,algpseudocode}
\usepackage{tikz}
\usepackage{pgfplots}
\pgfplotsset{compat=1.18}
\usetikzlibrary{arrows.meta,positioning,shapes.geometric,fit,calc,patterns,patterns.meta}
\usepackage{subcaption}
\definecolor{scxEEVDF}{HTML}{4D4D4D}
\definecolor{scxProxy}{HTML}{7F8C8D}
\definecolor{scxP2DQ}{HTML}{2B6CB0}
\definecolor{scxLAVD}{HTML}{D97706}
\definecolor{scxFCP}{HTML}{0F8B7D}
\definecolor{deadline}{HTML}{C53030}
\definecolor{resultGray}{HTML}{858585}
\definecolor{resultOrange}{HTML}{F6AD55}
\definecolor{resultCoral}{HTML}{E56B6F}
\definecolor{resultTeal}{HTML}{82C6BC}
\definecolor{resultBlue}{HTML}{55A9D8}
\definecolor{resultNavy}{HTML}{1769AA}
\pgfplotsset{scxfcp axis/.style={
  width=0.98\linewidth,
  height=3.75cm,
  tick label style={font=\scriptsize},
  label style={font=\footnotesize},
  title style={font=\footnotesize\bfseries},
  legend style={font=\scriptsize,draw=none,fill=none},
  axis line style={black!65},
  tick style={black!65},
  ymajorgrids,
  grid style={black!12},
  every axis plot/.append style={line width=0.9pt,mark size=1.6pt},
  every error bar/.append style={line width=0.55pt, solid}
}}
\newcommand{\scxfcp}{\texttt{scx\_fcp}}
\newcommand{\scxp}{\texttt{scx\_p2dq}}
\newcommand{\scxl}{\texttt{scx\_lavd}}
\newcommand{\schedext}{\texttt{sched\_ext}}
\setlength{\textwidth}{18cm}
\begin{document}
"""

FIGURES = [
    ("fig_mechanism.tex", "mechanism.svg", True),
    ("fig_result.tex", "result.svg", False),
    ("eval_ablation.tex", "ablation.svg", False),
    ("eval_pipeline.tex", "eval_pipeline.svg", False),
    ("eval_physical.tex", "eval_physical.svg", False),
    ("eval_framemetrics.tex", "eval_framemetrics.svg", False),
]


def main() -> None:
    BUILD.mkdir(exist_ok=True)
    OUT.mkdir(parents=True, exist_ok=True)
    for source, target, resize in FIGURES:
        name = source.removesuffix(".tex")
        wrapper = BUILD / f"{name}.tex"
        body = f"\\input{{{PAPER / 'figures' / source}}}"
        if resize:
            body = (
                "\\begin{minipage}{18cm}\\centering"
                f"\\resizebox{{18cm}}{{!}}{{{body}}}"
                "\\end{minipage}"
            )
        else:
            body = f"\\begin{{minipage}}{{18cm}}{body}\\end{{minipage}}"
        wrapper.write_text(PREAMBLE + body + "\n\\end{document}\n", encoding="utf-8")
        for _ in range(2):
            result = subprocess.run(
                ["pdflatex", "-interaction=nonstopmode", "-halt-on-error", wrapper.name],
                cwd=BUILD,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.STDOUT,
            )
            if result.returncode != 0:
                raise SystemExit(f"pdflatex failed for {source}")
        pdf = BUILD / f"{name}.pdf"
        subprocess.run(
            ["pdftocairo", "-svg", str(pdf), str(OUT / target)],
            check=True,
        )
        print(f"{source} -> assets/figures/{target}")

    # Prefer the paper's 300-dpi figure render; it is already cropped to the
    # figure bounding box and stays stable when the manuscript paginates.
    fig1 = PAPER / "figures" / "rendered" / "fig1.png"
    if fig1.exists():
        shutil.copyfile(fig1, OUT / "problem.png")
        print("figures/rendered/fig1.png -> assets/figures/problem.png")
    else:
        # Fallback: crop Figure 1 from page 2 of the manuscript.
        subprocess.run(
            [
                "pdftocairo", "-png", "-r", "300", "-f", "2", "-l", "2",
                "-x", "60", "-y", "300", "-W", "2450", "-H", "680",
                "-singlefile", str(PAPER / "main.pdf"), str(OUT / "problem"),
            ],
            check=True,
        )
        print("main.pdf page 2 (figure 1 crop) -> assets/figures/problem.png")


if __name__ == "__main__":
    main()
