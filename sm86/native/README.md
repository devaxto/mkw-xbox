# sm86/native

Hand-written SM86 decoder for the instruction forms consumed by the shader translator. No NVIDIA specification,
generated encoding tables, game words or external decoder are used by the implementation. Local comparisons against
the old decoder belong under `build/`; they are tests, never inputs to the decoder or its build.

| File | Purpose |
|---|---|
| `decode.h` | Allocation-free C interface: mnemonic, class identifier and fields with raw values, slot widths and symbols |
| `decode.c` | Hand-written opcode dispatch, operand forms and modifiers |
| `decoder.py` | Thin ctypes adapter; builds the C library under `build/` with the host C compiler |

The Python frontend uses this decoder by default; `SM86_DECODER=hand` (or `translate.py --decoder hand`) makes the selection explicit. `SM86_DECODER=spec` selects the old local oracle.
The binding uses `CC` (default `cc`, GCC/Clang flags) to compile a source-addressed shared library under
`build/sm86-native/`, published atomically so parallel workers can initialize together. Compilation reads only
`decode.c` and `decode.h`. The C interface itself needs neither Python nor a compiler at run time.

The supported interface is the translator's mnemonic, class identifiers, operand/modifier fields and symbols,
including both slots of constant-bank operands and the system-register aliases used by `thread.py`. This is a
decoder of the supported forms, not an exhaustive validator of every possible SM86 word.

No third-party implementation or encoding table was copied. Tests query the existing
[nvsass-disassembler](https://github.com/reoLantern/nvsass-disassembler) oracle (28f9064, MIT) through
`sass_decode.decode`, treating its decoded words as black-box answers. `tools/shaders/hand_decode_check.py` compares
all distinct words through each program's first undecodable word, including that boundary. `glsl_hash.py` compares
GLSL and reflection end to end; both tools accept a separate shader folder for each game version.
