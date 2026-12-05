#!/usr/bin/env python3
"""Generate a printable black-and-white 10-up (2x5) US Letter insert card sheet
for the American Embedded Isolated USB Hub.

Outputs:
  - isolated_usb_hub_card_10up.pdf  (8.5 x 11 in, 10 cards @ 3.5 x 2.0 in)
"""

import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
URL = "https://github.com/American-Embedded/Isolated_USB_Hub"
URL_DISPLAY = "github.com/American-Embedded/Isolated_USB_Hub"
FONT_PATH = os.path.expanduser("~/.local/share/fonts/berkeley-mono/Berkeley Mono Variable.otf")

# Monochrome B&W vector version of mech/ref/americanembedded-logo.svg (20x14 viewBox)
# Blue canton -> black, red stripes -> black, white stripes & '.*' -> white, with crisp black frame.
AMEMB_LOGO_BW_SVG = """<svg viewBox="-0.35 -0.35 20.7 14.7" xmlns="http://www.w3.org/2000/svg" shape-rendering="crispEdges">
  <rect x="0" y="0" width="20" height="14" fill="#ffffff"/>
  <rect x="0" y="0" width="10" height="10" fill="#000000"/>
  <rect x="10" y="0" width="10" height="2" fill="#000000"/>
  <rect x="10" y="4" width="10" height="2" fill="#000000"/>
  <rect x="10" y="8" width="10" height="2" fill="#000000"/>
  <rect x="0" y="12" width="20" height="2" fill="#000000"/>
  <path shape-rendering="geometricPrecision" fill="#ffffff"
    d="m 2.901623,6.798487 q -0.225632,0 -0.380351,-0.1547086 Q 2.373,6.4890699 2.373,6.2698994 2.373,6.050729 2.521272,5.9024666 2.675991,5.747758 2.901623,5.747758 q 0.212739,0 0.367458,0.1547086 Q 3.4238,6.050729 3.4238,6.2698994 q 0,0.2191705 -0.154719,0.373879 Q 3.114362,6.798487 2.901623,6.798487 Z M 5.615653,6.050729 4.95165,5.5221414 5.725245,4.7357062 4.758252,4.4585201 5.04835,3.7172082 5.892858,4.2006725 5.738139,3.201513 h 0.97344 L 6.505287,4.2006725 7.324008,3.7752239 7.627,4.490751 6.660006,4.72926 7.407815,5.5221414 6.737366,6.0442828 6.189402,5.1095852 Z"/>
  <rect x="0" y="0" width="20" height="14" fill="none" stroke="#000000" stroke-width="0.55"/>
</svg>"""


def make_qr_svg(url: str) -> str:
    # Level M with full 4-module quiet zone per QR specification
    raw = subprocess.check_output(
        ["qrencode", "-t", "SVG", "-l", "M", "-m", "4", "--svg-path", url],
        text=True,
    )
    m = re.search(r"(<svg\b.*</svg>)", raw, re.S)
    if not m:
        raise RuntimeError("Failed to parse SVG from qrencode")
    svg = m.group(1)
    svg = re.sub(r'\s+(width|height)="[^"]*"', "", svg, count=2)
    return svg


def build_html(qr_svg: str) -> str:
    font_css = ""
    if os.path.isfile(FONT_PATH):
        font_css = f"""
@font-face {{
  font-family: 'Berkeley Mono';
  src: url('file://{FONT_PATH}') format('opentype');
  font-weight: 100 900;
  font-style: normal;
}}
"""

    card_html = f"""
    <div class="card">
      <div class="hdr">
        <div class="logo">{AMEMB_LOGO_BW_SVG}</div>
        <div class="title-wrap">
          <div class="kicker">AMERICAN EMBEDDED</div>
          <div class="title">Isolated USB Hub</div>
        </div>
      </div>

      <div class="body">
        <div class="info">
          <div class="item"><b>DATA</b> &rarr; Host PC (USB-C)</div>
          <div class="item"><b>PWR</b> &rarr; 5V USB-C supply<br>
            <span class="sub">0.5A = 1 port &middot; 1.5A = 2 &middot; 3A = 4</span>
          </div>
          <div class="item"><b>Ports 1&ndash;4</b> &rarr; Isolated USB 2.0<br>
            <span class="sub">LED on = enabled + device attached</span>
          </div>
          <div class="panel-bar">
            <div class="sub">Control panel</div>
            <div class="urls"><b>http://usb.hub/</b> &middot; <b>192.168.7.1</b></div>
          </div>
        </div>
        <div class="qr-col">
          <div class="qr">{qr_svg}</div>
          <div class="qr-cap">HW &middot; FW &middot; DOCS</div>
        </div>
      </div>

      <div class="ftr">{URL_DISPLAY}</div>
    </div>
"""

    # Outer crop marks + small interior '+' ticks for a 2x5 grid of 3.5" x 2.0" cards
    # centered on 8.5" x 11.0" (left=0.75", top=0.50")
    v_xs = [0.75, 4.25, 7.75]
    h_ys = [0.50, 2.50, 4.50, 6.50, 8.50, 10.50]
    marks = []
    # Consistent 0.18" outer crop marks (0.24" to 0.42" top, 10.58" to 10.76" bottom — inside printer safe area)
    for x in v_xs:
        marks.append(f'<line x1="{x}" y1="0.24" x2="{x}" y2="0.42"/>')
        marks.append(f'<line x1="{x}" y1="10.58" x2="{x}" y2="10.76"/>')
    for y in h_ys:
        marks.append(f'<line x1="0.39" y1="{y}" x2="0.65" y2="{y}"/>')
        marks.append(f'<line x1="7.85" y1="{y}" x2="8.11" y2="{y}"/>')
    # Subtle interior '+' crosshairs at shared corners for scissor cutting without leaving border ink
    tick = 0.045
    for y in h_ys[1:-1]:
        x = v_xs[1]
        marks.append(f'<line x1="{x - tick:.4f}" y1="{y}" x2="{x + tick:.4f}" y2="{y}"/>')
        marks.append(f'<line x1="{x}" y1="{y - tick:.4f}" x2="{x}" y2="{y + tick:.4f}"/>')

    crop_svg = (
        '<svg class="crops" width="8.5in" height="11in" viewBox="0 0 8.5 11" '
        'xmlns="http://www.w3.org/2000/svg">'
        '<g stroke="#000000" stroke-width="0.008" stroke-linecap="square">'
        + "\n".join(marks)
        + "</g></svg>"
    )

    cards = "\n".join(card_html for _ in range(10))

    return f"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>Isolated USB Hub — 10-Up Insert Card</title>
<style>
{font_css}
@page {{
  size: 8.5in 11in;
  margin: 0;
}}
* {{
  box-sizing: border-box;
  margin: 0;
  padding: 0;
  -webkit-print-color-adjust: exact;
  print-color-adjust: exact;
}}
html, body {{
  width: 8.5in;
  height: 11in;
  background: #ffffff;
  color: #000000;
  font-family: 'Berkeley Mono', 'DejaVu Sans Mono', 'Liberation Mono', monospace;
  font-variant-ligatures: none;
  font-feature-settings: "liga" 0, "calt" 0, "zero" 0;
}}
.sheet {{
  position: relative;
  width: 8.5in;
  height: 11in;
  overflow: hidden;
}}
.crops {{
  position: absolute;
  left: 0;
  top: 0;
  width: 8.5in;
  height: 11in;
  pointer-events: none;
}}
.grid {{
  position: absolute;
  left: 0.75in;
  top: 0.50in;
  width: 7.00in;
  height: 10.00in;
  display: grid;
  grid-template-columns: 3.50in 3.50in;
  grid-template-rows: repeat(5, 2.00in);
}}
.card {{
  width: 3.50in;
  height: 2.00in;
  padding: 0.135in 0.145in 0.125in 0.145in;
  display: flex;
  flex-direction: column;
  justify-content: space-between;
  background: #ffffff;
}}
.hdr {{
  display: flex;
  align-items: center;
  gap: 0.10in;
  padding-bottom: 0.055in;
  border-bottom: 1.4pt solid #000000;
}}
.logo {{
  width: 0.48in;
  height: 0.336in;
  flex: none;
}}
.logo svg {{
  width: 100%;
  height: 100%;
  display: block;
}}
.title-wrap {{
  display: flex;
  flex-direction: column;
  line-height: 1.05;
}}
.kicker {{
  font-size: 5.6pt;
  font-weight: 700;
  letter-spacing: 0.14em;
}}
.title {{
  font-size: 12.4pt;
  font-weight: 800;
  letter-spacing: -0.02em;
  margin-top: 1pt;
}}
.body {{
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 0.06in;
  flex: 1;
  padding: 0.04in 0 0.03in 0;
}}
.info {{
  flex: 1;
  font-size: 6.9pt;
  line-height: 1.24;
  display: flex;
  flex-direction: column;
  gap: 3.0pt;
}}
.item b {{
  font-weight: 800;
}}
.sub {{
  font-size: 6.1pt;
}}
.panel-bar {{
  margin-top: 1pt;
  border-left: 2.4pt solid #000000;
  padding: 1pt 0 1pt 5pt;
  line-height: 1.22;
}}
.panel-bar .urls {{
  font-size: 6.9pt;
}}
.qr-col {{
  width: 0.98in;
  flex: none;
  display: flex;
  flex-direction: column;
  align-items: center;
}}
.qr {{
  width: 0.98in;
  height: 0.98in;
}}
.qr svg {{
  width: 100%;
  height: 100%;
  display: block;
}}
.qr-cap {{
  margin-top: 0;
  font-size: 5.6pt;
  font-weight: 700;
  letter-spacing: 0.08em;
}}
.ftr {{
  border-top: 0.6pt solid #000000;
  padding-top: 3pt;
  font-size: 6.8pt;
  font-weight: 700;
  text-align: left;
  letter-spacing: -0.015em;
}}
.sheet-note-l, .sheet-note-r {{
  position: absolute;
  bottom: 0.27in;
  font-size: 5.6pt;
  font-weight: 700;
  letter-spacing: 0.06em;
}}
.sheet-note-l {{
  left: 0.90in;
}}
.sheet-note-r {{
  right: 0.90in;
}}
</style>
</head>
<body>
<div class="sheet">
  {crop_svg}
  <div class="grid">
    {cards}
  </div>
  <div class="sheet-note-l">PRINT AT 100% SCALE (NO FIT-TO-PAGE)</div>
  <div class="sheet-note-r">10-UP 3.5&Prime; &times; 2.0&Prime; &middot; US LETTER 8.5&Prime; &times; 11&Prime;</div>
</div>
</body>
</html>
"""


def main() -> int:
    qr_svg = make_qr_svg(URL)
    html_path = os.path.join(HERE, "isolated_usb_hub_card_10up.html")
    pdf_path = os.path.join(HERE, "isolated_usb_hub_card_10up.pdf")
    with open(html_path, "w", encoding="utf-8") as f:
        f.write(build_html(qr_svg))

    subprocess.run(
        [
            "google-chrome",
            "--headless=new",
            "--disable-gpu",
            "--no-sandbox",
            "--no-pdf-header-footer",
            f"--print-to-pdf={pdf_path}",
            f"file://{html_path}",
        ],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    os.remove(html_path)
    print(f"Wrote {pdf_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
