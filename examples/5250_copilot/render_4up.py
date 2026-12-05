#!/usr/bin/env python3
"""Render the 4 captured live 5250 screens into an annotated 4-up SVG & retina PNG."""
from __future__ import annotations

import html
import json
import subprocess
from pathlib import Path

OUT_DIR = Path(__file__).resolve().parent
CAPTURES = json.loads((OUT_DIR / "captures.json").read_text(encoding="utf-8"))

# Authentic IBM 5250 phosphor color palette on deep CRT black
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

PANELS = [
    (
        "p1_intake",
        "1",
        "Free-Text Intake on 5250",
        "Clerk loads/pastes an unstructured AP email into 4 plain 5250 input lines and presses Enter.",
        [
            # (row_1based, col_start, col_end, stroke_color, label)
            (6, 2, 78, "#43c9cf", "Unstructured prose"),
            (11, 55, 76, "#6ea8ff", "Db2 AP_DOCS count: 0"),
        ],
    ),
    (
        "p2_credit",
        "2",
        "Live LLM → Tagged Union Arm 1 (CreditMemo)",
        "RPG blocks on Keyed *DTAQ → live LLM → BAMLRT SAP populates CreditMemo via DATA-INTO (3.71s).",
        [
            (4, 29, 44, "#eef6f0", "Union arm: CreditMemo"),
            (8, 29, 49, "#f4d35e", "Exact PACKED(13:2)"),
            (9, 29, 63, "#39d16f", "countprefix=num_"),
        ],
    ),
    (
        "p3_invoice",
        "3",
        "Live LLM → Tagged Union Arm 2 (VendorInvoice)",
        "After F6 posts CreditMemo to Db2, a second email resolves the VendorInvoice arm (2.93s).",
        [
            (4, 29, 47, "#eef6f0", "Union arm: VendorInvoice"),
            (8, 29, 49, "#f4d35e", "Exact PACKED(13:2)"),
            (9, 29, 57, "#39d16f", "Optional PO captured"),
        ],
    ),
    (
        "p4_db2_guard",
        "4",
        "Posted to Db2 + Fail-Loud Financial Guard",
        "Both rows live in Db2 AP_DOCS; ambiguous European decimal \"12,50\" is rejected cleanly (never 1250.00).",
        [
            (13, 1, 78, "#39d16f", "2 live rows in Db2 AP_DOCS"),
            (19, 1, 64, "#ff5c5c", "Fail-loud SAP guard"),
        ],
    ),
]


def render_svg() -> str:
    # Geometry
    cw = 7.4       # monospace char width
    ch = 14.5      # line height
    scr_w = int(80 * cw + 24)   # 616 px
    scr_h = int(23 * ch + 22)   # 355 px (rows 1..23)
    card_pad = 16
    card_hdr = 52
    card_w = scr_w + card_pad * 2
    card_h = scr_h + card_pad * 2 + card_hdr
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
        "</defs>",
        # Paper background
        f'<rect width="{total_w}" height="{total_h}" fill="#f5f6f8"/>',
        # Top title banner
        f'<rect x="0" y="0" width="{total_w}" height="4" fill="#1d4fb8"/>',
        f'<text x="{outer}" y="35" font-family="IBM Plex Sans, Helvetica Neue, Arial, sans-serif" font-size="22" font-weight="700" fill="#161a21">'
        f'ibm-i-baml · Live 5250 AP Document Copilot on IBM i 7.5 (TIMI)</text>',
        f'<text x="{outer}" y="57" font-family="IBM Plex Sans, Helvetica Neue, Arial, sans-serif" font-size="13" fill="#5d6676">'
        f'Real 24×80 tn5250 session: ILE RPG (APCOPILOT) → BAMLRT (*SRVPGM) → Keyed *DTAQ → Live LLM → RPG DATA-INTO → Db2 for i (AP_DOCS)</text>',
    ]

    for idx, (key, num, title, subtitle, annos) in enumerate(PANELS):
        col_i = idx % 2
        row_i = idx // 2
        cx = outer + col_i * (card_w + gap)
        cy = top_banner + row_i * (card_h + gap)
        sx = cx + card_pad
        sy = cy + card_hdr + 6

        # Card surface
        parts.append(
            f'<rect x="{cx}" y="{cy}" width="{card_w}" height="{card_h}" rx="10" '
            f'fill="#ffffff" stroke="#d8dce3" stroke-width="1" filter="url(#shadow)"/>'
        )
        # Step badge
        badge_fill = "#0b6b3a" if idx == 3 else "#1d4fb8"
        parts.append(f'<circle cx="{cx + 28}" cy="{cy + 26}" r="13" fill="{badge_fill}"/>')
        parts.append(
            f'<text x="{cx + 28}" y="{cy + 31}" text-anchor="middle" '
            f'font-family="IBM Plex Mono, Menlo, monospace" font-size="13" font-weight="700" fill="#ffffff">{num}</text>'
        )
        # Card title & subtitle
        parts.append(
            f'<text x="{cx + 50}" y="{cy + 25}" font-family="IBM Plex Sans, Helvetica Neue, Arial, sans-serif" '
            f'font-size="15" font-weight="700" fill="#161a21">{html.escape(title)}</text>'
        )
        parts.append(
            f'<text x="{cx + 50}" y="{cy + 43}" font-family="IBM Plex Sans, Helvetica Neue, Arial, sans-serif" '
            f'font-size="11.5" fill="#5d6676">{html.escape(subtitle)}</text>'
        )

        # CRT bezel & phosphor black screen
        parts.append(
            f'<rect x="{sx}" y="{sy}" width="{scr_w}" height="{scr_h}" rx="7" '
            f'fill="#0a0e0c" stroke="#1e2923" stroke-width="2"/>'
        )

        cells = CAPTURES[key]
        # Render rows 0..22 (DDS lines 1..23)
        for y in range(23):
            row = cells[y]
            py = sy + 18 + y * ch
            # Group contiguous cells with identical (fg, bold, ul) for clean <tspan> rendering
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
                    # Draw underlines only on true DDS DSPATR(UL) rows (input lines 6-9 & header row 12 on INPUTREC)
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

        # Crisp annotation highlight boxes + non-overlapping pill callouts
        for (r1, c1, c2, stroke_col, lbl) in annos:
            row_span = 2 if (key == "p4_db2_guard" and r1 == 13) else (3 if (key == "p1_intake" and r1 == 6) else 1)
            bx = sx + 10 + (c1 - 1) * cw
            by = sy + 6.5 + (r1 - 1) * ch
            bw = (c2 - c1 + 1) * cw + 4
            bh = row_span * ch - 0.5
            parts.append(
                f'<rect x="{bx:.1f}" y="{by:.1f}" width="{bw:.1f}" height="{bh:.1f}" rx="3.5" '
                f'fill="{stroke_col}" fill-opacity="0.08" stroke="{stroke_col}" stroke-width="1.25" stroke-dasharray="4 2"/>'
            )
            pw = len(lbl) * 6.4 + 14
            if key in ("p2_credit", "p3_invoice"):
                lx = bx + bw + 8
                if lx + pw > sx + scr_w - 8:
                    lx = sx + scr_w - pw - 8
                ly = by - 0.5
            elif key == "p4_db2_guard" and r1 == 13:
                # Place cleanly in empty space below row 14 (row 15 is blank!)
                lx = sx + scr_w - pw - 8
                ly = by + bh + 4
            elif key == "p4_db2_guard" and r1 == 19:
                lx = sx + scr_w - pw - 8
                ly = by - 0.5
            else:
                lx = min(sx + scr_w - pw - 8, bx + bw - pw)
                ly = by - 17.5
            parts.append(
                f'<rect x="{lx:.1f}" y="{ly:.1f}" width="{pw:.1f}" height="15.5" rx="3" fill="{stroke_col}"/>'
            )
            pill_txt_col = "#0a0e0c" if stroke_col in ("#f4d35e", "#43c9cf", "#39d16f", "#eef6f0") else "#ffffff"
            parts.append(
                f'<text x="{lx + pw / 2:.1f}" y="{ly + 11:.1f}" text-anchor="middle" '
                f'font-family="IBM Plex Sans, Helvetica Neue, Arial, sans-serif" font-size="10" font-weight="700" '
                f'fill="{pill_txt_col}">{html.escape(lbl)}</text>'
            )

    # Footer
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
