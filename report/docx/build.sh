#!/bin/bash
# Rebuild report/Mini2_Report.docx from report/Mini2_Report.md (needs pandoc).
# reference.docx = styles (Calibri, bordered tables); marks.lua = yellow highlight
# for the [1L]/[3L] placeholders and grey [FIGURE] lines.
set -e
cd "$(dirname "$0")"
TMP=$(mktemp)
grep -v '^# CMPE 275 Mini 2 Report' ../Mini2_Report.md > "$TMP"
pandoc "$TMP" -f markdown+autolink_bare_uris+lists_without_preceding_blankline \
    --shift-heading-level-by=-1 \
    -M title="CMPE 275 Mini 2 Report: PGAS with Remote Procedures over gRPC" \
    --reference-doc reference.docx --lua-filter marks.lua -o ../Mini2_Report.docx
rm -f "$TMP"
zip -d ../Mini2_Report.docx '*/' >/dev/null 2>&1 || true
echo "wrote report/Mini2_Report.docx"
