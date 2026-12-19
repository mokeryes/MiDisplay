# Upstream Version & Minimal Trim Manifest

- **Upstream Repository**: `https://github.com/xiph/opus.git`
- **Upstream Version**: `v1.5.2` (annotated tag `5ec2f3c915d0529b94a3a302969c673531654824`)
- **Upstream Commit SHA**: `ddbe48383984d56acd9e1ab6a090c54ca6b735a6`
- **License**: BSD-3-Clause (see verbatim `LICENSE` copied from upstream `COPYING`)

## Retained Files (Minimal Pure C99 48 kHz 5 ms CELT Subset)

- `include/`:
  - `opus_defines.h`, `opus_types.h`, `opus_custom.h` (upstream public headers)
  - `midisplay_opus.h` (MiDisplay C99 FFI header exposing `md_opus_*`)
- `celt/`:
  - Pure C99 CELT sources (`18` `.c` files): `bands.c`, `celt.c`, `celt_decoder.c`, `celt_encoder.c`, `celt_lpc.c`, `cwrs.c`, `entcode.c`, `entdec.c`, `entenc.c`, `kiss_fft.c`, `laplace.c`, `mathops.c`, `mdct.c`, `modes.c`, `pitch.c`, `quant_bands.c`, `rate.c`, `vq.c`
  - Supporting pure C99 float CELT headers (`25` `.h` files): `_kiss_fft_guts.h`, `arch.h`, `bands.h`, `celt.h`, `celt_lpc.h`, `cpu_support.h`, `cwrs.h`, `ecintrin.h`, `entcode.h`, `entdec.h`, `entenc.h`, `float_cast.h`, `kiss_fft.h`, `laplace.h`, `mathops.h`, `mdct.h`, `mfrngcod.h`, `modes.h`, `os_support.h`, `pitch.h`, `quant_bands.h`, `rate.h`, `stack_alloc.h`, `static_modes_float.h`, `vq.h`
- `src/`:
  - `midisplay_opus.c` (minimal RFC 6716 48 kHz 5 ms Fullband CELT-only wrapper over `celt_encoder_*` / `celt_decoder_*`)

## Excluded Components & Rationale

1. **`silk/` (SILK narrowband/wideband speech codec)**: Excluded because MiDisplay Phase 1.5 operates exclusively in 48 kHz 5 ms Fullband CELT-only low-delay mode (`OPUS_APPLICATION_RESTRICTED_LOWDELAY`, RFC 6716 config `29`), where SILK is never active (`>= 10 ms` only). Removing SILK cuts binary size dramatically while keeping full RFC 6716 CELT bitstream compatibility.
2. **`dnn/` (`DRED`, `OSCE`, `LPCNet`, `src/analysis.c`, `src/mlp*.c`)**: Excluded to avoid multi-megabyte neural weights and heavy analyzer tables unnecessary for fixed-mode 5 ms CELT streaming.
3. **Architecture-specific assembly & intrinsics (`celt/arm/`, `celt/x86/`, `celt/mips/`)**: Excluded so the bundled static library compiles identically with zero patches across macOS (`arm64` / `x86_64`), Windows (`msvc /MD`), Linux (`gnu`), and OpenHarmony (`linux-ohos`) using pure C99 + stack temporary allocation (`VAR_ARRAYS` / `USE_ALLOCA`).
4. **Fixed-point & custom-mode build paths (`fixed_*.h`, `static_modes_fixed*.h`, `celt/tests/`, `celt/dump_modes/`, `opus_custom_demo.c`)**: Excluded because MiDisplay audio pipelines process `f32` PCM natively at 48 kHz with the standard static CELT mode (`mode48000_960_120`).
