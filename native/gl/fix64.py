#!/usr/bin/env python3
"""emugen 的解碼器假設指標大小的型別在線路上和主機上一樣大；
在 64 位元主機上 GLsizeiptr／GLintptr／GLeglImageOES 只傳 4 bytes，改成先讀 32 位元再轉型。"""
import re
import sys

for path in sys.argv[1:]:
    src = open(path).read()
    src = re.sub(r"\*\((GLsizeiptr|GLintptr) \*\)", r"(\1)*(int32_t *)", src)
    src = re.sub(r"\*\(GLeglImageOES \*\)", r"(GLeglImageOES)(uintptr_t)*(uint32_t *)", src)
    if "#include <stdint.h>" not in src:
        src = "#include <stdint.h>\n" + src
    open(path, "w").write(src)
