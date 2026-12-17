# Independent float64 reference

This package is a development-only mathematical oracle for JPEGTool. It does not read or write JPEG files and does not import the C++ implementation. All floating-point calculations use `float64`.

## Setup and tests

Use Python 3.10 or newer. Install the one development dependency and run the analytic tests from the repository root:

```powershell
python -m pip install -r reference/requirements.txt
python -m unittest discover -s reference/tests -t reference -v
```

The fixed, small input/output vectors live in `vectors/analytic_vectors.json`. Their expected values are literals from hand-computed transforms, edge-replicated box averages, rounding examples, and error calculations; tests do not generate expected values by calling the implementation.

## Reference conventions

- Orientations 1–8 follow the EXIF/TIFF mapping. Block coefficients use row/column order `(block_y, block_x, frequency_v, frequency_u)`.
- The DCT-II matrix is orthonormal. Its rows are frequency indices and its columns are sample indices, so `dct2(X) = D @ X @ D.T` and `idct2(F) = D.T @ F @ D`.
- Chroma target sample `(i, j)` is centered at source coordinate `(2*i + 0.5, 2*j + 0.5)`. The separable low-pass kernels receive `(source_index - center) / 2`.
- `box`, `bilinear`, `bicubic`, `lanczos2`, `lanczos3`, and `mitchell-netravali` use fixed kernels (`mitchell` is accepted as an alias). Their support radii are respectively `0.5`, `1`, `2`, `2`, `3`, and `2` in scaled coordinates. Box is 1 inside its strict half-width; bilinear is `max(1-|x|, 0)`; bicubic is Keys cubic with `a=-0.5`; Lanczos is `sinc(x)*sinc(x/radius)`; Mitchell–Netravali uses `B=C=1/3`. Each output's included tap weights are normalized by their sum. The default edge rule replicates the nearest visible sample. `mirror` reflects without repeating an endpoint.
- Chroma output dimensions are `ceil(width/2)` by `ceil(height/2)`. No sample clipping or intermediate integer rounding occurs in filtering.
- Optional `anti_ringing=True` clamps each separable pass to the minimum and maximum source samples included in that pass's tap neighborhood; the default remains linear and unclipped.
- Quantization divides by the explicit table and rounds exact half values away from zero. Error metrics operate on visible 2D sample planes; block boundaries are clipped to their visible extent.

The package is intentionally an independent reference, not a production JPEG path or a second implementation of JPEG file I/O.
