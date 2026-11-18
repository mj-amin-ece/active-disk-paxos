# The slides of the group L talk: `make` builds adp_slides.pdf (the slides) and adp_slides_notes.pdf (each slide with
# its speaker notes on the right) with latexmk in build/, then copies both PDFs beside the sources.
LATEXMK = latexmk -pdf -interaction=nonstopmode -halt-on-error -outdir=build
FIGURES = $(wildcard ../figures/*.pdf)
TABLES  = $(wildcard ../generated/*.tex)

all: adp_slides.pdf adp_slides_notes.pdf

adp_slides.pdf: adp_slides.tex $(FIGURES) $(TABLES)
	$(LATEXMK) adp_slides.tex
	cp build/adp_slides.pdf adp_slides.pdf

adp_slides_notes.pdf: adp_slides_notes.tex adp_slides.tex $(FIGURES) $(TABLES)
	$(LATEXMK) adp_slides_notes.tex
	cp build/adp_slides_notes.pdf adp_slides_notes.pdf

clean:
	rm -rf build

.PHONY: all clean
