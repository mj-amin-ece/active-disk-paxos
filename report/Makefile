# The report: `make` builds adp_report.pdf; `make tables CSV=<csv> ...` regenerates its tables and figures first.
CSV ?= ../results/adp/adp.csv

adp_report.pdf: adp_report.tex results_section.tex results_cloudlab.tex results_analysis.tex
	latexmk -pdf -interaction=nonstopmode -halt-on-error adp_report.tex

tables:
	python3 make_tables.py $(CSV)

clean:
	latexmk -C adp_report.tex

.PHONY: tables clean
