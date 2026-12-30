# Embedded Latin faces

`liberation_sans_lat.ttf` and `liberation_mono_lat.ttf` are 201-character
subsets of Liberation Sans and Liberation Mono Regular, release 2.1.5
(https://github.com/liberationfonts/liberation-fonts), under the SIL Open Font
License 1.1. `liberation_*_lat_ttf.S` include them in liblvgl and libgui.

To rebuild them from an installed Liberation 2.1.5:

    utils/liberation-font-subset.py /usr/share/fonts/liberation

The characters are those of the committed face. The committed modification time
is kept, so fontTools 4.61.1 reproduces the files byte for byte (`--check`).
Another fontTools release may order or encode tables differently: compare the
character set and glyphs then, not the bytes.

## UI fonts

The LVGL UI uses Latin subsets of IBM Plex Sans Medium (500) and Bold
(700), from @ibm/plex-sans 2.0.0, complete WOFF files. The subsets are
renamed Aux Latin in accordance with the reserved name in OFL-IBM.txt.
They cover Latin, Latin Extended Additional, punctuation, currency and
letterlike symbols. The original Liberation Sans symbols remain available
to existing callers.

WenQuanYi Micro Hei Mono (wqy-mono-microhei.ttf from evsio0n/simple-init,
root/usr/share/fonts, Apache 2.0) supplies CJK glyphs and monospace text.
See LICENSE-MicroHei.txt. The lazy fallback chain retains the external
CJK extension and the bundled Font Awesome glyphs.
