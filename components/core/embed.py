"""Turns settings.html into a C string: embed.py in.html out.c"""
import sys

text = open(sys.argv[1], encoding="utf-8").read()
with open(sys.argv[2], "w", encoding="utf-8") as out:
    out.write("const char settings_page[] =\n")
    for line in text.splitlines():
        raw = "".join(chr(b) if 32 <= b < 127 and b not in b'"\\?' else "\\%03o" % b for b in line.encode())
        out.write('"%s\\n"\n' % raw)
    out.write(";\n")
