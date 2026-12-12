# The group L report: `make` builds adp_report.pdf in build/ and copies it here.
adp_report.pdf: adp_report.tex $(wildcard figures/*.pdf)
	latexmk -pdf -interaction=nonstopmode -halt-on-error -outdir=build adp_report.tex
	cp build/adp_report.pdf adp_report.pdf

clean:
	rm -rf build

.PHONY: clean
