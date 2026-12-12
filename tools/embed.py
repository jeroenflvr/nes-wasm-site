#!/usr/bin/env python3
"""Precompresses the site's files and generates a C++ source file that embeds them (with .incbin).

The emulator files are served from /v/<content hash>/ so they can be cached forever; index.html
(always revalidated with its ETag) refers to them through the {{V}} placeholder.
The games in --games are served from /g/<content hash>/<file name>, and {{GAMES}} becomes their <option> list.
"""
import html as htmllib
import argparse
import base64
import gzip
import hashlib
import os
import re
import shutil
import subprocess
import sys
import urllib.parse

DIST_FILES = [
    'mesen-nes-player.js',
    'mesen-nes.js',
    'mesen-nes-core.js',
    'mesen-nes-core.wasm',
    'mesen-nes-audio-worklet.js',
]

TYPES = {
    '.html': 'text/html; charset=utf-8',
    '.js': 'text/javascript; charset=utf-8',
    '.wasm': 'application/wasm',
}

GAME_EXTS = {'.nes', '.fds', '.nsf', '.nsfe', '.unf', '.unif', '.zip', '.7z'}

IMMUTABLE = 'public, max-age=31536000, immutable'


def write_if_changed(path, data):
    if isinstance(data, str):
        data = data.encode()
    if os.path.exists(path):
        with open(path, 'rb') as f:
            if f.read() == data:
                return
    with open(path, 'wb') as f:
        f.write(data)


def brotli(data):
    if not shutil.which('brotli'):
        return None
    return subprocess.run(['brotli', '-q', '11', '-w', '24', '-c'], input=data, stdout=subprocess.PIPE, check=True).stdout


def csp_hash(text):
    return "'sha256-" + base64.b64encode(hashlib.sha256(text.encode()).digest()).decode() + "'"


def html_csp(html, form_action="'none'"):
    scripts = re.findall(r'<script[^>]*>(.*?)</script>', html, re.S)
    styles = re.findall(r'<style[^>]*>(.*?)</style>', html, re.S)
    return '; '.join([
        "default-src 'none'",
        "script-src 'self' 'wasm-unsafe-eval' " + ' '.join(csp_hash(s) for s in scripts),
        "style-src " + ' '.join(csp_hash(s) for s in styles),
        "img-src data:",
        "connect-src 'self'",
        "base-uri 'none'",
        "form-action " + form_action,
        "frame-ancestors 'none'",
    ])


def slug(name):
    """Same as slugify() in src/store.cpp: lowercase ASCII letters/digits separated by single dashes."""
    name = ''.join(chr(ord(c) + 32) if 'A' <= c <= 'Z' else c for c in name)
    out = re.sub(r'[^a-z0-9]+', '-', name).strip('-')
    return out[:64].rstrip('-')


def c_string(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--web', required=True, help='folder with index.html')
    ap.add_argument('--dist', required=True, help="Mesen's Wasm/dist folder")
    ap.add_argument('--games', help='folder with games to embed')
    ap.add_argument('--out', required=True, help='output folder')
    args = ap.parse_args()

    files = {}
    for name in DIST_FILES:
        path = os.path.join(args.dist, name)
        if not os.path.exists(path):
            sys.exit(f'Missing {path} - build the Mesen Wasm core first (make -C <MesenCE>/Wasm)')
        with open(path, 'rb') as f:
            files[name] = f.read()

    version = hashlib.sha256(b''.join(hashlib.sha256(files[n]).digest() for n in DIST_FILES)).hexdigest()[:12]

    games, options, slugs = [], [], {}
    if args.games and os.path.isdir(args.games):
        for name in sorted(os.listdir(args.games), key=str.lower):
            if os.path.splitext(name)[1].lower() not in GAME_EXTS:
                continue
            s = slug(os.path.splitext(name)[0])
            if not s or s in slugs:
                sys.exit(f'{name}: its name is empty or the same as {slugs.get(s)} once normalized ("{s}")')
            slugs[s] = name
            with open(os.path.join(args.games, name), 'rb') as f:
                data = f.read()
            url = f'/g/{hashlib.sha256(data).hexdigest()[:12]}/{urllib.parse.quote(name)}'
            title = re.sub(r'[-_ ]+', ' ', os.path.splitext(name)[0]).strip().upper()
            games.append((url, data, os.path.splitext(name)[1].lower(), IMMUTABLE, None))
            options.append(f'<option value="{htmllib.escape(url)}">{htmllib.escape(title)}</option>')

    with open(os.path.join(args.web, 'index.html'), encoding='utf-8') as f:
        html = f.read().replace('{{V}}', version).replace('{{GAMES}}', ''.join(options))

    with open(os.path.join(args.web, 'login.html'), encoding='utf-8') as f:
        login = f.read()

    assets = [('/', html.encode(), '.html', 'no-cache', html_csp(html))]
    assets += [('/login', login.encode(), '.html', 'no-store', html_csp(login, "'self'"))]
    # Same page with its "wrong password" message shown (CSS only, so the CSP hashes don't change)
    bad = login.replace('<p id="bad" hidden>', '<p id="bad">')
    assets += [('/login-bad', bad.encode(), '.html', 'no-store', html_csp(bad, "'self'"))]
    assets += games
    assets += [(f'/v/{version}/{n}', files[n], os.path.splitext(n)[1], IMMUTABLE, None) for n in DIST_FILES]

    blobdir = os.path.join(args.out, 'blobs')
    os.makedirs(blobdir, exist_ok=True)

    asm, table = [], []
    total = {'raw': 0, 'gzip': 0, 'br': 0}
    digest = hashlib.sha256()
    for i, (url, data, ext, cache, csp) in enumerate(assets):
        variants = {'raw': data, 'gzip': gzip.compress(data, 9, mtime=0), 'br': brotli(data)}
        blobs = {}
        for kind, blob in variants.items():
            # Only keep compressed versions that are worth it
            if blob is None or (kind != 'raw' and len(blob) > len(data) * 0.95):
                blobs[kind] = None
                continue
            path = os.path.abspath(os.path.join(blobdir, f'{i}.{kind}'))
            write_if_changed(path, blob)
            digest.update(blob)
            sym = f'nes_asset_{i}_{kind}'
            asm.append(f'.global {sym}\\n.type {sym}, %object\\n.balign 16\\n{sym}:\\n.incbin \\"{path}\\"\\n')
            blobs[kind] = (sym, len(blob))
            total[kind] += len(blob)

        def blob_expr(b):
            return f'{{{b[0]}, {b[1]}}}' if b else '{nullptr, 0}'

        etag = '"' + hashlib.sha256(data).hexdigest()[:16] + '"'
        table.append('\t{' + ', '.join([
            c_string(url), c_string(TYPES.get(ext, 'application/octet-stream')), c_string(etag), c_string(cache),
            c_string(csp) if csp else 'nullptr',
            blob_expr(blobs['raw']), blob_expr(blobs['gzip']), blob_expr(blobs['br']),
        ]) + '},')

    externs = sorted({line.split('\\n')[0].split()[1] for line in asm})
    # The digest makes this file change whenever an embedded blob does, so that it gets recompiled
    src = f'// Generated by tools/embed.py - do not edit\n// Content: {digest.hexdigest()}\n#include "assets.h"\n\n'
    src += 'asm(".pushsection .rodata\\n"\n' + ''.join(f'\t"{a}"\n' for a in asm) + '\t".popsection\\n");\n\n'
    src += 'extern "C" {\n' + ''.join(f'extern const unsigned char {s}[];\n' for s in externs) + '}\n\n'
    src += 'static const Asset kAssets[] = {\n' + '\n'.join(table) + '\n};\n\n'
    src += ('const Asset* findAsset(std::string_view path) {\n'
            '\tif(path == "/index.html") path = "/";\n'
            '\tfor(const Asset& a : kAssets) {\n'
            '\t\tif(path == a.path) return &a;\n'
            '\t}\n'
            '\treturn nullptr;\n'
            '}\n\n')
    src += 'static const char* const kGameSlugs[] = {' + ', '.join(c_string(s) for s in sorted(slugs)) + (', ' if slugs else '') + 'nullptr};\n\n'
    src += ('bool isEmbeddedGame(std::string_view slug) {\n'
            '\tfor(const char* const* s = kGameSlugs; *s; s++) {\n'
            '\t\tif(slug == *s) return true;\n'
            '\t}\n'
            '\treturn false;\n'
            '}\n')
    write_if_changed(os.path.join(args.out, 'assets.gen.cpp'), src)

    print(f'Embedded {len(assets)} files ({len(games)} games) (version {version}): '
          f"raw {total['raw'] // 1024} KB, gzip {total['gzip'] // 1024} KB, brotli {total['br'] // 1024} KB")


if __name__ == '__main__':
    main()
