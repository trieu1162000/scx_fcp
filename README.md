# scx_fcp project page

Academic project page for `scx_fcp`, following the PaperBanana/Nerfies layout:
teaser, abstract, method overview, evaluation figures, and BibTeX.

## Live site

```text
https://trieu1162000.github.io/scx_fcp/
```

Served from the `gh-pages` branch of
`git@github.com:trieu1162000/scx_fcp.git`.

## Preview locally

```bash
cd ~/workspace/scx_fcp_ghpages
python3 -m http.server 8000
```

Open `http://127.0.0.1:8000/`.

## Content

- `index.html`: project-page narrative and headline table.
- `assets/figures/problem.png`: theory/problem figure, copied from the paper's
  300-dpi `figures/rendered/fig1.png` (fallback: crop page 2 of `main.pdf`).
- `assets/figures/mechanism.svg`: method/architecture figure, generated from
  `scx_fcp_paper/figures/fig_mechanism.tex`.
- `assets/figures/eval_*.svg`, `result.svg`, `ablation.svg`: evaluation figures
  generated from the current paper TikZ sources.
- `assets/scx_fcp_paper.pdf`: current manuscript.

## Refresh the paper PDF

```bash
cp ~/workspace/scx_fcp_paper/main.pdf assets/scx_fcp_paper.pdf
```

## Rebuild figures from the paper

```bash
cd ~/workspace/scx_fcp_ghpages
python3 build_figures.py
```

`build_figures.py` compiles `fig_mechanism`, `fig_result`, `eval_ablation`,
`eval_pipeline`, `eval_physical`, and `eval_framemetrics` to SVG with `pdflatex`
and `pdftocairo`. It copies the paper's 300-dpi Figure 1 render
(`figures/rendered/fig1.png`) to `problem.png`; if that file is absent, it
falls back to cropping page 2 of `main.pdf`.

## Publish

```bash
git add index.html README.md build_figures.py assets/
git commit -m "website: refresh academic project page"
git push origin gh-pages
```

Pushing is a human action; do not run it from an automated agent.
