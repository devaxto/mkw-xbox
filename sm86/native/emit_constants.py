"""Emit game-free GLSL helper text and deterministic LOP3 expressions as C constants.

This is an ahead-of-time maintenance tool, never run by the C API. No shader or NVIDIA input is read.
Usage: uv run sm86/native/emit_constants.py
"""

import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "sm86/translate"), str(ROOT / "sm86/translate/frontend")]
from glsl import common, head


def main():
    values = {k: v for module in (common, head) for k, v in vars(module).items() if k.isupper() and isinstance(v, str)}
    header = "/* Game-free constants from glsl/common.py and head.py; regenerate with emit_constants.py. */\n"
    h = header + "#ifndef SM86_GLSL_CONSTANTS_H\n#define SM86_GLSL_CONSTANTS_H\n"
    c = header + '#include "constants.h"\n'
    for name, value in sorted(values.items()):
        h += f"extern const char st_{name}[];\n"
        c += (
            f"const char st_{name}[] =\n"
            + "\n".join(json.dumps(line, ensure_ascii=True) for line in value.splitlines(keepends=True))
            + ";\n"
        )
    h += "extern const char *const st_lop3_forms[256];\n#endif\n"
    c += (
        "const char *const st_lop3_forms[256] = {\n"
        + "\n".join(json.dumps(common.LOP3_FORMS[k]) + "," if k in common.LOP3_FORMS else "0," for k in range(256))
        + "\n};\n"
    )
    (ROOT / "sm86/native/constants.h").write_text(h)
    (ROOT / "sm86/native/constants.c").write_text(c)


if __name__ == "__main__":
    main()
