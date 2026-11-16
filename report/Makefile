# The report: `make` builds adp_report.pdf; `make tables` regenerates its tables and figures first, from the CSVs of the
# local run, of the cluster of VMs and of the CloudLab campaign (a CSV that does not exist yet is skipped).
CSV ?= ../results/adp/local/adp-local.csv ../results/adp/limavm/adp-limavm.csv ../results/adp/adp.csv

# The build runs in build/, so an editor that compiles the .tex beside it on every save cannot write the same .aux
# meanwhile; two writers of one .aux have broken the build here. The PDF is then copied beside the sources.
adp_report.pdf: adp_report.tex results_section.tex results_cloudlab.tex results_analysis.tex bonus_section.tex \
		$(wildcard generated/*.tex) $(wildcard figures/*.pdf)
	latexmk -pdf -interaction=nonstopmode -halt-on-error -outdir=build adp_report.tex
	cp build/adp_report.pdf adp_report.pdf

tables:
	python3 make_tables.py $(CSV)

clean:
	rm -rf build

.PHONY: tables clean
