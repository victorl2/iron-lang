Pictures drawn for these tests (`pattern` in `jpeg_ops.py`) and written by
`cjpeg` of libjpeg-turbo 2.1.5.1 with the sampling factors and the options in
the name of the file.

- `pixels.txt`: the name, the width, the height, the layout, and the SHA-256
  of the pixels that `djpeg` of the same version gives.
- `written.txt`: the width, the height, the layout, the kind of `pattern`, the
  quality, the sampling, and the SHA-256 of the file that
  `cjpeg -baseline -quality Q -sample S` writes.
