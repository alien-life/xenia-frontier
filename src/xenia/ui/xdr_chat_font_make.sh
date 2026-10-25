#!/usr/bin/env bash
# XeniaDestiny (CHAT-C): regenerates xdr_chat_font.inc (the chat font embedded in the binary) from the system's DejaVu Sans
# (Debian / Ubuntu package fonts-dejavu-core 2.37; licence: xdr_chat_font_LICENSE.txt). Needs fontTools (pyftsubset).
# The glyph set matches ImGuiDrawer::AddFontsForXdrChat's ranges: Basic Latin, Latin-1, Latin Extended-A, the Romanian comma
# letters, Greek, basic Cyrillic + Ukrainian ghe, general punctuation, euro, trademark, U+FFFD. Hinting and layout tables dropped.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="${1:-/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf}"
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
pyftsubset "$SRC" --unicodes="U+0020-007E,U+00A0-017F,U+0218-021B,U+0370-03FF,U+0400-045F,U+0490-0491,U+2010-2027,U+2030-203A,U+20AC,U+2122,U+FFFD" \
    --no-hinting --layout-features='' --drop-tables+=GPOS,GSUB,GDEF,kern,FFTM,MATH --name-IDs='*' --output-file="$TMP/f.ttf"
python3 - "$TMP/f.ttf" "$HERE/xdr_chat_font.inc" "$(sha256sum "$SRC" | cut -c1-16)" <<'PY'
import sys
data = open(sys.argv[1], 'rb').read()
out = ['// XeniaDestiny (CHAT-C): DejaVu Sans 2.37 (Bitstream Vera licence + public-domain DejaVu changes, see xdr_chat_font_LICENSE.txt),',
       '// subset by xdr_chat_font_make.sh from a source of sha256 %s...; %d bytes. Generated: do not edit.' % (sys.argv[3], len(data)),
       'static const unsigned char kXdrChatFontTtf[%d] = {' % len(data)]
for i in range(0, len(data), 24):
    out.append('    ' + ','.join('0x%02X' % b for b in data[i:i + 24]) + ',')
out.append('};')
open(sys.argv[2], 'w').write('\n'.join(out) + '\n')
PY
echo "wrote $HERE/xdr_chat_font.inc"
