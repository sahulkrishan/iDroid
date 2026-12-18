#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

"""The terms of the sources named on standard input, one path a line, that name no license
(no SPDX identifier) but carry their own: the comment their first copyright line is in, from that
line on, its copyright notices whole (a notice wrapped over lines too), each distinct text of
terms once (the notices aside), under the first source that carries it. For the bundled Mesa
drivers' notices (build-gpu.sh, mesa_notices). An optional root argument strips that prefix
from the printed source path."""

import os
import re
import sys

COMMENT = re.compile(r'^\s*(/\*|\*|//|#|;|--)')
MARKER = re.compile(r'^\s*(/\*+|\*+(?!/)|//+|#+|;+|--)\s?')
# A copyright line: the word and a year, a (c) or a "by"; not "copyright notice" in a clause.
HOLDER = re.compile(r'(?i)^\s*(copyright\s*(\(c\)|©|\d|by\b)|\(c\)\s*\d)')
TERMS = re.compile(r'(?i)permission|redistribution|licen[cs]e')


def terms(text):
    """The comment of `text`'s (a source's start) terms and what tells them apart, or None where
    it names a license or has none."""
    if 'SPDX-License-Identifier' in text:
        return None
    m = re.search(r'(?im)^.*copyright', text)
    if not m:
        return None
    start = text.rfind('\n', 0, m.start()) + 1
    opened = text.rfind('/*', 0, m.start())
    in_block = opened >= 0 and text.find('*/', opened, m.start()) < 0
    lines = []
    for line in text[start:].splitlines():
        if not in_block and not COMMENT.match(line):
            break
        lines.append(MARKER.sub('', re.sub(r'\s*\*+/\s*$', '', line)).rstrip())
        if in_block and '*/' in line:
            break
    # The terms without the notices, a notice's lines up to the next blank one: what tells
    # two sources' terms apart.
    rest, notice = [], False
    for line in lines:
        notice = bool(HOLDER.match(line)) or (notice and bool(line.strip()))
        if not notice:
            rest.append(line)
    rest = '\n'.join(rest)
    if not TERMS.search(rest):
        return None
    return '\n'.join(lines).strip('\n'), ' '.join(rest.split()).lower()


def main():
    root = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else None
    seen = {}
    for path in sys.stdin.read().split('\n'):
        if not path:
            continue
        try:
            with open(path, encoding='utf-8', errors='replace') as f:
                found = terms(f.read(40000))
        except OSError:
            continue
        if found:
            seen.setdefault(found[1], [found[0], []])[1].append(path)
    for body, paths in seen.values():
        more = ' and %d more' % (len(paths) - 1) if len(paths) > 1 else ''
        shown = (os.path.relpath(os.path.abspath(paths[0]), root) if root
                 else re.sub(r'^.*?/mesa/', '', paths[0])).replace(os.sep, '/')
        print('--- %s%s' % (shown, more))
        print(body)
        print()


if __name__ == '__main__':
    main()
