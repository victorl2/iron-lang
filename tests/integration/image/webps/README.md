Pictures drawn from formulas and written by `cwebp` of libwebp 1.3.2, with
the kind of picture and the options in the name of the file, and what `dwebp`
of the same version makes of them.

- `pixels.txt`: the name, the width, the height, the layout, and the first 24
  digits of the SHA-256 of the pixels as RGBA (`dwebp -pam`).
- `drawn.txt`: the kind and the seed of a file that `webp_reference.py` draws,
  and the same digits for its pixels. `webp_ops.py --record=N --dwebp=PATH`
  writes it.
