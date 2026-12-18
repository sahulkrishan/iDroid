#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

"""Check the app's string resources without an Android SDK. Partial translations are OK."""

import argparse
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET

# Language, optional region, or a BCP 47 resource qualifier. Skip themes in e.g. values-v31.
LOCALE = re.compile(r'values-(?!car$)(?:[a-z]{2,3}(?:-r(?:[A-Z]{2}|[0-9]{3}))?'
                    r'|b\+[a-z]{2,3}(?:\+[A-Za-z0-9]+)*)')
# The app uses numbered Java format arguments, plus a few single, unnumbered ones.
FORMAT = re.compile(r'%%|%n|%(?:([1-9][0-9]*)\$)?([bBhHsScCdoxXeEfgGaA])')


def arguments(node, *, expect_format=False):
    text = ''.join(node.itertext())
    if not text.strip():
        raise ValueError('empty text (omit an untranslated resource to allow fallback)')
    if not expect_format and node.get('formatted') == 'false':
        return []
    args = []
    end = 0
    for match in FORMAT.finditer(text):
        if '%' in text[end:match.start()]:
            raise ValueError('invalid format before ' + match.group())
        end = match.end()
        index, kind = match.groups()
        if kind:
            args.append((int(index) if index else None, kind))
    if ((expect_format or end) and '%' in text[end:]) or re.search(r'%[0-9]+\$', text[end:]):
        raise ValueError('unsupported format (use %% for a percent sign in formatted text)')
    if len(args) > 1 and any(i is None for i, _ in args):
        raise ValueError('number each argument, e.g. %1$s and %2$d')
    # 按参数编号比较，允许译文调整语序，也允许单个 %s 写成 %1$s。
    return sorted((i or 1, kind) for i, kind in args)


def plural_arguments(node, *, expect_format=False):
    forms = {}
    for item in node.findall('item'):
        quantity = item.get('quantity')
        if quantity not in ('zero', 'one', 'two', 'few', 'many', 'other'):
            raise ValueError(f'invalid plural quantity: {quantity!r}')
        if quantity in forms:
            raise ValueError(f'duplicate plural quantity: {quantity}')
        try:
            forms[quantity] = arguments(item, expect_format=expect_format)
        except ValueError as e:
            raise ValueError(f'{quantity}: {e}') from e
    if 'other' not in forms:
        raise ValueError('missing plural quantity: other')
    return forms


def read(folder, formatted_plurals=()):
    entries = {}
    for path in sorted(folder.glob('*.xml')):
        try:
            root = ET.parse(path).getroot()
        except ET.ParseError as e:
            raise ValueError(f'{path}: {e}') from e
        for node in root:
            if node.tag not in ('string', 'string-array', 'plurals'):
                continue
            name = node.get('name')
            if not name:
                raise ValueError(f'{path}: unnamed {node.tag}')
            key = (node.tag, name)
            if key in entries:
                raise ValueError(f'{path}: duplicate {name} (also in {entries[key][0]})')
            try:
                if node.tag == 'plurals':
                    signature = plural_arguments(node, expect_format=name in formatted_plurals)
                else:
                    # An array is indexed by code: check each item's arguments at its own index.
                    items = [node] if node.tag == 'string' else node.findall('item')
                    signature = [arguments(item) for item in items]
            except ValueError as e:
                raise ValueError(f'{path}: {name}: {e}') from e
            entries[key] = (path, signature, node.get('translatable') != 'false')
    return entries


def check(res, missing, required):
    defaults = read(res / 'values')
    if not defaults:
        raise ValueError(f'{res}/values: no default strings')
    keys = {key for key, (_, _, translate) in defaults.items() if translate}
    # A translated quantity may omit all arguments, but the caller still formats its text.
    formatted_plurals = {name for (kind, name), (_, forms, _) in defaults.items()
                        if kind == 'plurals' and any(forms.values())}
    folders = {p for p in res.iterdir() if p.is_dir() and LOCALE.fullmatch(p.name)}
    for language in required + ([missing] if missing else []):
        if not LOCALE.fullmatch(language):
            raise ValueError('use a language resource directory, e.g. values-es')
        folders.add(res / language)
    errors = []
    for folder in sorted(folders):
        translated = read(folder, formatted_plurals)
        for key, (path, signature, _) in translated.items():
            _, name = key
            if key not in defaults:
                errors.append(f'{path}: {name}: no default resource')
            elif key not in keys:
                errors.append(f'{path}: {name}: marked translatable="false" in values')
            elif key[0] == 'plurals':
                # All forms share the caller's arguments, not the default locale's quantity rules.
                allowed = {arg for form in defaults[key][1].values() for arg in form}
                for quantity, args in signature.items():
                    unexpected = set(args) - allowed
                    if unexpected:
                        errors.append(f'{path}: {name}[{quantity}]: unsupported arguments '
                                      f'{sorted(unexpected)}; allowed {sorted(allowed)}')
            elif signature != defaults[key][1]:
                errors.append(f'{path}: {name}: expected {defaults[key][1]}, got {signature}')
        absent = keys - translated.keys()
        print(f'{folder.name}: {len(keys) - len(absent)}/{len(keys)} resources present')
        if folder.name == missing or folder.name in required:
            for key in sorted(absent):
                print(f'  {defaults[key][0].name}: {key[1]}')
        if absent and folder.name in required:
            errors.append(f'{folder.name}: {len(absent)} missing resources')
    if errors:
        raise ValueError('\n'.join(errors))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--res', type=Path, default=Path(__file__).resolve().parents[1] / 'app/res')
    parser.add_argument('--missing', metavar='values-LANG', help='list untranslated keys for a language')
    parser.add_argument('--require-complete', metavar='values-LANG', nargs='+', default=[],
                        help='fail on missing translations in the named directories')
    options = parser.parse_args()
    try:
        check(options.res, options.missing, options.require_complete)
    except (OSError, ValueError) as error:
        sys.exit(str(error))
