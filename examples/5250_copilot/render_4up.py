#!/usr/bin/env python3
"""Render the 4 captured live 5250 screens into a high-contrast, editorial-annotated 4-up SVG & retina PNG."""
from __future__ import annotations

import html
import json
import subprocess
from pathlib import Path

OUT_DIR = Path(__file__).resolve().parent
CAPTURES = json.loads((OUT_DIR / "captures.json").read_text(encoding="utf-8"))

FG_MAP = {
    "default": "#39d16f",
    "green":   "#39d16f",
    "cyan":    "#43c9cf",
    "blue":    "#6ea8ff",
    "white":   "#eef6f0",
    "yellow":  "#f4d35e",
    "brown":   "#f4d35e",
    "red":     "#ff5c5c",
    "magenta": "#ff7ccb",
}

# Distinct editorial annotation palette (warm coral-vermilion — NEVER appears in 5250 CRT text!)
ANNO_FILL = "#ff5a1f"
ANNO_STROKE = "#ff7849"
ANNO_FONT = "Georgia, 'Times New Roman', serif"

# Each highlight: (badge_text, row_1based, row_span, col_start, col_end, bubble_side, y_nudge)
PANELS = [
    {
        "key": "p1_intake",
        "step": "1",
        "title": "Free-Text Intake on 5250",
        "highlights": [
            ("A", 6, 3, 2, 78, "top-right", 0),
            ("B", 11, 1, 55, 76, "left", 0),
        ],
        "notes": [
            ("A", "Clerk pastes an unstructured vendor email into a standard 5250 screen and presses Enter."),
            ("B", "Db2 AP_DOCS starts empty (0 rows); RPG sends text via Keyed *DTAQ (BAMLREQ) — zero sockets."),
        ],
    },
    {
        "key": "p2_credit",
        "step": "2",
        "title": "Live LLM → CreditMemo Arm (3.71s)",
        "highlights": [
            ("C", 4, 1, 29, 44, "right", 0),
            ("D", 8, 1, 29, 49, "right", -8),
            ("E", 9, 1, 29, 63, "right", 8),
        ],
        "notes": [
            ("C", "BAMLRT (*SRVPGM/TIMI) receives the LLM reply on BAMLRES and resolves CreditMemo via DATA-INTO."),
            ("D", "\"$310.25\" coerces to exact PACKED(13:2);  (E) optional orig_invoice sets num_orig_invoice = 1."),
        ],
    },
    {
        "key": "p3_invoice",
        "step": "3",
        "title": "Live LLM → VendorInvoice Arm (2.93s)",
        "highlights": [
            ("F", 4, 1, 29, 47, "right", 0),
            ("G", 8, 1, 29, 49, "right", -8),
            ("H", 9, 1, 29, 57, "right", 8),
        ],
        "notes": [
            ("F", "After F6 posts the credit memo to Db2, a second messy email resolves the VendorInvoice arm."),
            ("G", "\"$1,250.00\" lands in PACKED(13:2);  (H) captures optional PO-7741 for review before posting."),
        ],
    },
    {
        "key": "p4_db2_guard",
        "step": "4",
        "title": "In-Situ Db2 Resolution + Fail-Loud Guard",
        "highlights": [
            ("I", 6, 1, 2, 74, "bottom-right", 0),
            ("J", 13, 2, 1, 78, "bottom-right", 0),
            ("K", 19, 1, 1, 64, "right", 0),
        ],
        "notes": [
            ("J", "Resolution happens in-situ: both verified records now live in Db2 AP_DOCS (Total Posted: 2)."),
            ("I", "(I → K) Ambiguous decimal \"12,50\" is rejected loudly on-screen (rc=10) — never posted as 1250.00."),
        ],
    },
]


def render_svg() -> str:
    cw = 7.4
    ch = 14.5
    scr_w = int(80 * cw + 24)    # 616 px
    scr_h = int(23 * ch + 22)    # 355 px
    card_pad = 16
    card_hdr = 44
    card_ftr = 76                # generous legend strip below CRT
    card_w = scr_w + card_pad * 2
    card_h = card_hdr + scr_h + card_ftr + card_pad
    gap = 22
    outer = 28
    top_banner = 74

    total_w = outer * 2 + card_w * 2 + gap
    total_h = top_banner + card_h * 2 + gap + outer + 28

    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{total_w}" height="{total_h}" viewBox="0 0 {total_w} {total_h}">',
        "<defs>",
        '  <filter id="shadow" x="-3%" y="-3%" width="106%" height="108%">',
        '    <feDropShadow dx="0" dy="3" stdDeviation="6" flood-color="#0f172a" flood-opacity="0.10"/>',
        "  </filter>",
        '  <filter id="pinshadow" x="-25%" y="-25%" width="150%" height="150%">',
        '    <feDropShadow dx="0" dy="2" stdDeviation="2.5" flood-color="#000000" flood-opacity="0.65"/>',
        "  </filter>",
        "</defs>",
        f'<rect width="{total_w}" height="{total_h}" fill="#f5f6f8"/>',
        f'<rect x="0" y="0" width="{total_w}" height="4" fill="#1d4fb8"/>',
        f'<text x="{outer}" y="35" font-family="IBM Plex Sans, Helvetica Neue, Arial, sans-serif" font-size="22" font-weight="700" fill="#161a21">'
        f'ibm-i-baml · Live 5250 AP Document Copilot on IBM i 7.5 (TIMI)</text>',
        f'<text x="{outer}" y="57" font-family="IBM Plex Sans, Helvetica Neue, Arial, sans-serif" font-size="13" fill="#5d6676">'
        f'Real 24×80 tn5250 session: ILE RPG (APCOPILOT) → BAMLRT (*SRVPGM) → Keyed *DTAQ → Live LLM → RPG DATA-INTO → Db2 (AP_DOCS)</text>',
    ]

    for idx, panel in enumerate(PANELS):
        key = panel["key"]
        col_i = idx % 2
        row_i = idx // 2
        cx = outer + col_i * (card_w + gap)
        cy = top_banner + row_i * (card_h + gap)
        sx = cx + card_pad
        sy = cy + card_hdr

        # Card surface
        parts.append(
            f'<rect x="{cx}" y="{cy}" width="{card_w}" height="{card_h}" rx="10" '
            f'fill="#ffffff" stroke="#d8dce3" stroke-width="1" filter="url(#shadow)"/>'
        )
        # Step badge + title
        step_fill = "#0b6b3a" if idx == 3 else "#1d4fb8"
        parts.append(f'<circle cx="{cx + 28}" cy="{cy + 22}" r="12" fill="{step_fill}"/>')
        parts.append(
            f'<text x="{cx + 28}" y="{cy + 26.5}" text-anchor="middle" '
            f'font-family="IBM Plex Mono, Menlo, monospace" font-size="12.5" font-weight="700" fill="#ffffff">{panel["step"]}</text>'
        )
        parts.append(
            f'<text x="{cx + 49}" y="{cy + 27}" font-family="IBM Plex Sans, Helvetica Neue, Arial, sans-serif" '
            f'font-size="15.5" font-weight="700" fill="#161a21">{html.escape(panel["title"])}</text>'
        )

        # CRT bezel & phosphor black screen
        parts.append(
            f'<rect x="{sx}" y="{sy}" width="{scr_w}" height="{scr_h}" rx="7" '
            f'fill="#0a0e0c" stroke="#1e2923" stroke-width="2"/>'
        )

        # Render 23 lines of live 5250 screen
        cells = CAPTURES[key]
        for y in range(23):
            row = cells[y]
            py = sy + 18 + y * ch
            x = 0
            while x < 80:
                c = row[x]
                fg_key = c["fg"].lower()
                color = FG_MAP.get(fg_key, "#39d16f")
                if c["bold"] and fg_key == "default":
                    color = "#eef6f0"
                ul = c["ul"]
                bold = c["bold"]
                x0 = x
                run = []
                while x < 80:
                    c2 = row[x]
                    fg2 = FG_MAP.get(c2["fg"].lower(), "#39d16f")
                    if c2["bold"] and c2["fg"].lower() == "default":
                        fg2 = "#eef6f0"
                    if fg2 == color and c2["ul"] == ul and c2["bold"] == bold:
                        run.append(c2["ch"])
                        x += 1
                    else:
                        break
                txt = "".join(run)
                if txt.strip() or ul:
                    px = sx + 12 + x0 * cw
                    draw_ul = ul and (key in ("p1_intake", "p4_db2_guard")) and (y in (5, 6, 7, 8, 11))
                    if draw_ul:
                        ux2 = px + len(txt) * cw
                        parts.append(
                            f'<line x1="{px:.1f}" y1="{py + 2.5:.1f}" x2="{ux2:.1f}" y2="{py + 2.5:.1f}" '
                            f'stroke="{color}" stroke-opacity="0.45" stroke-width="1"/>'
                        )
                    if txt.strip():
                        fw = "700" if bold else "400"
                        parts.append(
                            f'<text x="{px:.1f}" y="{py:.1f}" xml:space="preserve" '
                            f'font-family="IBM Plex Mono, Menlo, Consolas, monospace" '
                            f'font-size="11.8" font-weight="{fw}" fill="{color}">{html.escape(txt)}</text>'
                        )

        # High-contrast editorial callout boxes + large serif pin badges (visually distinct from CRT!)
        r_bub = 12.5
        for (badge, r1, rspan, c1, c2, side, ynudge) in panel["highlights"]:
            bx = sx + 10 + (c1 - 1) * cw
            by = sy + 6.5 + (r1 - 1) * ch
            bw = (c2 - c1 + 1) * cw + 4
            bh = rspan * ch - 0.5
            parts.append(
                f'<rect x="{bx:.1f}" y="{by:.1f}" width="{bw:.1f}" height="{bh:.1f}" rx="4" '
                f'fill="{ANNO_FILL}" fill-opacity="0.11" stroke="{ANNO_STROKE}" stroke-width="1.8"/>'
            )

            if side == "right":
                mx = bx + bw + 24
                my = by + bh / 2 + ynudge
                parts.append(
                    f'<line x1="{bx + bw:.1f}" y1="{by + bh / 2:.1f}" x2="{mx - r_bub:.1f}" y2="{my:.1f}" '
                    f'stroke="{ANNO_STROKE}" stroke-width="2"/>'
                )
            elif side == "left":
                mx = bx - 22
                my = by + bh / 2 + ynudge
                parts.append(
                    f'<line x1="{bx:.1f}" y1="{by + bh / 2:.1f}" x2="{mx + r_bub:.1f}" y2="{my:.1f}" '
                    f'stroke="{ANNO_STROKE}" stroke-width="2"/>'
                )
            elif side == "top-right":
                mx = bx + bw - 14
                my = by - 16 + ynudge
                parts.append(
                    f'<line x1="{mx:.1f}" y1="{by:.1f}" x2="{mx:.1f}" y2="{my + r_bub:.1f}" '
                    f'stroke="{ANNO_STROKE}" stroke-width="2"/>'
                )
            else:  # bottom-right
                mx = bx + bw - 14
                my = by + bh + 16 + ynudge
                parts.append(
                    f'<line x1="{mx:.1f}" y1="{by + bh:.1f}" x2="{mx:.1f}" y2="{my - r_bub:.1f}" '
                    f'stroke="{ANNO_STROKE}" stroke-width="2"/>'
                )

            parts.append(
                f'<circle cx="{mx:.1f}" cy="{my:.1f}" r="{r_bub}" '
                f'fill="{ANNO_FILL}" stroke="#ffffff" stroke-width="2.2" filter="url(#pinshadow)"/>'
            )
            parts.append(
                f'<text x="{mx:.1f}" y="{my + 5.2:.1f}" text-anchor="middle" '
                f'font-family="{ANNO_FONT}" font-size="15.5" font-weight="700" '
                f'fill="#ffffff">{badge}</text>'
            )

        # Clean, larger legend strip below CRT with matching serif coral badges
        ny_base = sy + scr_h + 26
        for n_idx, (badge, note_text) in enumerate(panel["notes"]):
            ny = ny_base + n_idx * 28
            parts.append(
                f'<circle cx="{sx + 11}" cy="{ny - 4.5}" r="10.5" fill="{ANNO_FILL}"/>'
            )
            parts.append(
                f'<text x="{sx + 11}" y="{ny + 0.3:.1f}" text-anchor="middle" '
                f'font-family="{ANNO_FONT}" font-size="13" font-weight="700" '
                f'fill="#ffffff">{badge}</text>'
            )
            parts.append(
                f'<text x="{sx + 29}" y="{ny:.1f}" font-family="IBM Plex Sans, Helvetica Neue, Arial, sans-serif" '
                f'font-size="12.2" font-weight="500" fill="#1e2430">{html.escape(note_text)}</text>'
            )

    parts.append(
        f'<text x="{outer}" y="{total_h - 12}" font-family="IBM Plex Mono, Menlo, monospace" font-size="10.5" fill="#5d6676">'
        f'Captured live on IBM i 7.5 (zero PASE, zero outbound LPAR sockets) · github.com/apullin/ibm-i-baml</text>'
    )
    parts.append("</svg>")
    return "\n".join(parts)


def main() -> None:
    svg_path = OUT_DIR / "5250_copilot_4up.svg"
    png_path = OUT_DIR / "5250_copilot_4up.png"
    svg_path.write_text(render_svg(), encoding="utf-8")
    subprocess.run(
        ["rsvg-convert", "--zoom=2", str(svg_path), "-o", str(png_path)],
        check=True,
    )
    print(f"Wrote {svg_path} and {png_path} ({png_path.stat().st_size:,} bytes)")


if __name__ == "__main__":
    main()
