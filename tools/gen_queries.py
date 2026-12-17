#!/usr/bin/env python3
from pathlib import Path
langs = [('c','c'),('json','json'),('rust','rust'),('python','python'),('javascript','javascript')]
out = ['/* Generated from third_party/<lang>/highlights.scm. Do not edit. */\n#ifndef QUILL_SYNTAX_QUERIES_H\n#define QUILL_SYNTAX_QUERIES_H\n\n']
for name, folder in langs:
    text = Path(f'third_party/{folder}/highlights.scm').read_text()
    out.append(f'static const char quill_query_{name}[] =\n')
    for line in text.splitlines(True):
        esc = line.replace('\\', '\\\\').replace('"', '\\"').replace('?', '\\?').replace('\n', '\\n')
        out.append(f'"{esc}"\n')
    out.append(';\n\n')
out.append('#endif\n')
Path('syntax_queries.h').write_text(''.join(out))
