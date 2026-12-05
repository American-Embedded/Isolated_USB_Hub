# Shared geometry for the two-piece printed case of the isolated USB hub board.
# Millimetres. Modelled in the board's frame: origin at the board centre,
# board bottom at z=0, board top (components) towards +z.
#   top : the shell over the components (SEAM_Z .. TOP_Z): logo, lettering,
#         LED tunnels, screw posts.
#   base: the shell under the board (-BASE_T .. SEAM_Z): the screws go in
#         through it.
# The seam runs through the middle of the USB-C ports, so each port opening is
# half in each piece. Both pieces print flat outer face down, open side up,
# with every notch open upward: no supports, no bridges over the ports.
import math, os, re, tempfile
import FreeCAD as App
import Part

V = App.Vector

# ---- board (from hardware/Isolated_USB_Hub.kicad_pcb) ---------------------------
BOARD_CX, BOARD_CY = 156.125, 91.0        # KiCad coordinates of the origin
BOARD_T = 1.6
BOARD_HALF_X = 32.625                     # board edge, x
BOARD_HALF_Y = 32.5                       # board edge, y, on the four-port strip
BOARD_MAIN_Y = 25.5                       # board edge, y, on the main body
BOARD_STEP_X = 25.625                     # where the body widens into the strip
BOARD_R = 3.5                             # board corner radius
HOLES = [(-29.125, 22.0), (-29.125, -22.0), (29.125, 29.0), (29.125, -29.0)]
CONN_FACE_L = -34.075                     # front face of J1/J2 (x)
CONN_FACE_R = 33.775                      # front face of J5/J7/J9/J11 (x)
PORTS_L = [12.5, -12.5]                   # J2 (aux power), J1 (host): y
PORTS_R = [18.0, 6.0, -6.0, -18.0]        # J9, J5, J11, J7: y
CONN_Z0, CONN_Z1 = 1.6, 4.9               # receptacle shell, bottom and top
COMP_TOP = 4.9                            # tallest part above board bottom
LEDS = [(-18.475, -9.4325), (-1.825, -22.1),          # D1 host, D2 isolated side
        (21.425, 12.7), (21.425, 0.7), (21.425, -11.3), (21.425, -23.3)]  # D5 D3 D6 D4
LED_TOP = 2.7                             # top of an LED above board bottom

# ---- case ------------------------------------------------------------------
WALL = 2.0                                # side wall
GAP = 0.3                                 # board edge to wall
STEP_R = 3.0                              # inside corner where the strip begins
CEIL_GAP = 0.3                            # tallest part to tray ceiling
ROOF = 2.2                                # tray flat face thickness
EDGE_CHAMFER = 0.6                        # outer edges, both on the print bed

WIN_W, WIN_MARGIN = 9.6, 0.25             # port opening around the receptacle shell
PLUG_W, PLUG_TOP = 13.0, 6.6              # pocket for the plug's overmold
PLUG_R = 2.0

LAP_W, LAP_H = 1.0, 0.8                   # light curtain: the base wall's inner half rises into the top
LAP_CLR = 0.15

# screws: McMaster 92727A584 — M2 x 8 mm Torx rounded-head thread-forming for plastic, up from underneath
SCREW_LEN = 8.0
PILOT_D = 1.75                            # in the tray posts (sized for FDM shrinkage + M2 thread-forming)
POST_D = 5.4
POST_FLARE_R = 0.9                        # conical root gusset at the roof so posts don't shear on tightening
POST_FLARE_H = 1.2
CLEAR_D = 2.4                             # through the base
HEAD_D = 4.0                              # 92727A584 rounded head (~3.8 mm OD); seats in a 45-degree cone
SEAT_T = 2.6                              # base left under the head -> 3.8 mm thread engagement in top post
HEAD_DEPTH = 1.8                          # how deep the head's rim sits (flush/recessed)

# LED tunnels: a walled tube from each LED up to a hole in the top
TUNNEL_D = 1.6                            # bore and hole
TUNNEL_WALL = 0.42                        # one perimeter; clears the fuse beside D3..D6
TUNNEL_GAP = 0.25                         # tube end above the LED

FLOOR_GAP = 1.0                           # air under the board (solder joints)

# artwork on the top shell's outer face, board frame
DEBOSS = 0.6
FONT = os.path.expanduser('~/.local/share/fonts/berkeley-mono/Berkeley Mono Variable.otf')
FONT_WEIGHT = 700
LOGO_SVG = 'mech/ref/americanembedded-logo.svg'
LOGO_W = 22.0                             # the SVG is 20 x 14 -> 22.0 x 15.4 mm
LOGO_TOP = LOGO_W * 14.0 / 20.0 / 2.0     # vertically centred (y = 0)
ART_CX = 0.0                              # horizontally centred (x = 0)
TEXT = []                                 # label text removed; centred logo + port marks only
TEXT_W = 44.0                             # width of the longest line
TEXT_TOP = 9.0                            # y of the first line's cap top
TEXT_PITCH = 5.2

# port indicators on the top outer face (bold + deep so they read clearly in black PETG)
MARK_DEBOSS = 0.8                         # deeper than tagline (ROOF=2.2 leaves 1.4 mm solid)
MARK_WEIGHT = 900                         # Black weight for thick, high-contrast strokes
PORT_NUMS_R = ['1', '2', '3', '4']        # physical top-to-bottom order: J9=1, J5=2, J11=3, J7=4 (remapped in firmware)
PORT_NUM_H = 6.2                          # cap height of right-side port numbers
PORT_NUM_X = 27.4                         # x centre of right-side port numbers
PORT_LABEL_H = 4.4                        # cap height of PWR / DATA labels

# ---- derived ---------------------------------------------------------------
CAV_X0 = -BOARD_HALF_X - GAP
CAV_X1 = BOARD_HALF_X + GAP
CEIL_Z = COMP_TOP + CEIL_GAP
TOP_Z = CEIL_Z + ROOF
BASE_T = SEAT_T + HEAD_DEPTH              # base underside to board bottom
SEAM_Z = (CONN_Z0 + CONN_Z1) / 2          # middle of the receptacles
PILOT_DEPTH = SCREW_LEN - SEAT_T - BOARD_T + 0.8


def outline(grow, z, h):
    """The cavity's outline grown by `grow`, as a prism from z to z+h.
    It follows the board: the main body, then the wider four-port strip."""
    ym, ys = BOARD_MAIN_Y + GAP + grow, BOARD_HALF_Y + GAP + grow
    xs = BOARD_STEP_X - GAP - grow
    a = Part.makeBox(xs + 1 - (CAV_X0 - grow), 2 * ym, h, V(CAV_X0 - grow, -ym, z))
    b = Part.makeBox(CAV_X1 + grow - xs, 2 * ys, h, V(xs, -ys, z))
    s = a.fuse(b).removeSplitter()
    vert = [e for e in s.Edges if e.BoundBox.ZLength > h - 1e-6]
    inner = [e for e in vert if abs(e.BoundBox.XMin - xs) < 1e-6
             and abs(abs(e.BoundBox.YMin) - ym) < 1e-6]
    outer = [e for e in vert if not any(e.isSame(i) for i in inner)]
    s = s.makeFillet(BOARD_R + GAP + grow - 0.05, outer)   # a hair under a full round
    vert = [e for e in s.Edges if e.BoundBox.ZLength > h - 1e-6
            and e.BoundBox.XLength < 1e-6 and e.BoundBox.YLength < 1e-6]
    inner = [e for e in vert if abs(e.BoundBox.XMin - xs) < 1e-6
             and abs(abs(e.BoundBox.YMin) - ym) < 1e-6]
    return s.makeFillet(STEP_R - grow, inner)


def ring(grow_in, grow_out, z, h):
    return outline(grow_out, z, h).cut(outline(-grow_in, z, h))


def _slab(z0, z1):
    return Part.makeBox(200, 200, z1 - z0, V(-100, -100, z0))


def shell():
    """Both pieces as one closed box: walls, floor, roof and the port openings."""
    h = TOP_Z + BASE_T
    body = outline(WALL, -BASE_T, h)
    ends = [e for e in body.Edges if e.BoundBox.ZLength < 1e-6]
    body = body.makeChamfer(EDGE_CHAMFER, ends)
    body = body.cut(outline(0, -FLOOR_GAP, CEIL_Z + FLOOR_GAP))
    for side, face, ports in ((-1, CONN_FACE_L, PORTS_L), (1, CONN_FACE_R, PORTS_R)):
        for y in ports:
            # opening around the receptacle shell, through the wall
            z0, z1 = CONN_Z0 - WIN_MARGIN, CONN_Z1 + WIN_MARGIN
            win = Part.makeBox(2 * WALL + 2, WIN_W, z1 - z0,
                               V(side * (BOARD_HALF_X + GAP + WALL / 2) - WALL - 1, y - WIN_W / 2, z0))
            body = body.cut(win.makeFillet(1.0, [e for e in win.Edges if e.BoundBox.XLength > 1]))
            # pocket for the plug's overmold, from the receptacle's face outward
            pk = Part.makeBox(WALL + 1, PLUG_W, PLUG_TOP,
                              V(face if side > 0 else face - WALL - 1, y - PLUG_W / 2, 0))
            body = body.cut(pk.makeFillet(PLUG_R, [e for e in pk.Edges if e.BoundBox.XLength > 1]))
    return body.removeSplitter()


def build_top(art=True):
    box = shell()
    body = box.common(_slab(SEAM_Z, TOP_Z + 1))
    body = body.cut(ring(0, LAP_W + LAP_CLR, SEAM_Z - 1, LAP_H + LAP_CLR + 1))
    for (x, y) in HOLES:
        body = body.fuse(Part.makeCylinder(POST_D / 2, CEIL_Z - BOARD_T, V(x, y, BOARD_T)))
        # conical root gusset at the ceiling (prints wide-to-narrow upside down, no supports)
        body = body.fuse(Part.makeCone(POST_D / 2, POST_D / 2 + POST_FLARE_R, POST_FLARE_H,
                                       V(x, y, CEIL_Z - POST_FLARE_H)))
    z0 = LED_TOP + TUNNEL_GAP
    for (x, y) in LEDS:
        body = body.fuse(Part.makeCylinder(TUNNEL_D / 2 + TUNNEL_WALL, CEIL_Z - z0, V(x, y, z0)))
    for (x, y) in HOLES:
        body = body.cut(Part.makeCylinder(PILOT_D / 2, PILOT_DEPTH, V(x, y, BOARD_T)))
    for (x, y) in LEDS:
        body = body.cut(Part.makeCylinder(TUNNEL_D / 2, TOP_Z - z0 + 2, V(x, y, z0 - 1)))
    body = body.removeSplitter()
    if art:
        art_faces = [logo_faces()] + (text_faces()[0] if TEXT else [])
        for t in art_faces:
            t = t.translated(V(0, 0, TOP_Z - DEBOSS))
            body = body.cut(t.extrude(V(0, 0, DEBOSS + 1)))
        for t in port_mark_faces():
            t = t.translated(V(0, 0, TOP_Z - MARK_DEBOSS))
            body = body.cut(t.extrude(V(0, 0, MARK_DEBOSS + 1)))
    return body


def build_base():
    box = shell()
    body = box.common(_slab(-BASE_T - 1, SEAM_Z))
    body = body.fuse(box.common(ring(0, LAP_W, SEAM_Z, LAP_H)))
    for (x, y) in HOLES:                  # the board rests on these
        body = body.fuse(Part.makeCylinder(POST_D / 2, FLOOR_GAP + 0.1, V(x, y, -FLOOR_GAP - 0.1)))
    for (x, y) in HOLES:
        body = body.cut(Part.makeCylinder(CLEAR_D / 2, BASE_T + 2, V(x, y, -BASE_T - 1)))
        d = HEAD_DEPTH + (HEAD_D - CLEAR_D) / 2
        body = body.cut(Part.makeCone(CLEAR_D / 2 + d, CLEAR_D / 2, d, V(x, y, -BASE_T)))
    return body.removeSplitter()


# ---- artwork ---------------------------------------------------------------
def _bold_font(weight=FONT_WEIGHT):
    """A static bold cut of the variable font, made on the fly."""
    try:
        from fontTools.ttLib import TTFont
        from fontTools.varLib import instancer
        f = TTFont(FONT)
        loc = {a.axisTag: a.defaultValue for a in f['fvar'].axes}
        loc['wght'] = weight
        out = os.path.join(tempfile.gettempdir(), f'case_lettering_font_{int(weight)}.otf')
        instancer.instantiateVariableFont(f, loc).save(out)
        return out
    except Exception:
        return FONT


def _faces(wires):
    """Faces from outline wires, holes found by nesting."""
    fs = sorted([Part.Face(w) for w in wires if w.isClosed()], key=lambda f: -f.Area)
    out = []
    for f in fs:
        c = f.CenterOfMass if f.Area > 1e-9 else None
        p = f.Vertexes[0].Point
        host = next((i for i, o in enumerate(out) if o[0].isInside(p, 1e-4, True)), None)
        if host is None:
            out.append([f, []])
        elif not any(h.isInside(p, 1e-4, True) for h in out[host][1]):
            out[host][1].append(f)
        else:                              # an island inside a hole
            out.append([f, []])
    return [o.cut(Part.makeCompound(hs)) if hs else o for o, hs in out]


def text_faces():
    font = _bold_font()
    lines = []
    for t in TEXT:
        chars = Part.makeWireString(t, font, 10.0, 0)
        fs = [f for ch in chars for f in _faces(ch)]
        lines.append(Part.makeCompound(fs))
    cap = Part.makeCompound([f for f in _faces(Part.makeWireString('H', font, 10.0, 0)[0])]).BoundBox.YMax
    k = TEXT_W / max(l.BoundBox.XLength for l in lines)
    out = []
    for i, l in enumerate(lines):
        b = l.BoundBox
        l = l.copy(); l.scale(k)
        l.translate(V(ART_CX - k * (b.XMin + b.XMax) / 2, TEXT_TOP - k * cap - i * TEXT_PITCH, 0))
        out.append(l)
    return out, k * cap


def _svg_path(d, n=8):
    """Closed polylines from the m/l/h/v/q/z commands of an SVG path."""
    tok = re.findall(r'[a-zA-Z]|-?\d*\.?\d+(?:e-?\d+)?', d)
    i, cmd, cur, start, polys, pts = 0, None, 0j, 0j, [], []
    def num():
        nonlocal i
        v = complex(float(tok[i]), float(tok[i + 1])); i += 2
        return v
    while i < len(tok):
        if tok[i].isalpha():
            cmd = tok[i]; i += 1
            if cmd in 'zZ':
                polys.append(pts); pts = []; cur = start
                continue
        rel = cmd.islower()
        if cmd in 'mM':
            cur = (cur if rel else 0) + num(); start = cur; pts = [cur]
            cmd = 'l' if rel else 'L'
        elif cmd in 'lL':
            cur = (cur if rel else 0) + num(); pts.append(cur)
        elif cmd in 'qQ':
            c = (cur if rel else 0) + num(); e = (cur if rel else 0) + num()
            for k in range(1, n + 1):
                t = k / n
                pts.append((1 - t) ** 2 * cur + 2 * (1 - t) * t * c + t * t * e)
            cur = e
        elif cmd in 'hH':
            v = float(tok[i]); i += 1
            cur = complex(cur.real + v if rel else v, cur.imag); pts.append(cur)
        elif cmd in 'vV':
            v = float(tok[i]); i += 1
            cur = complex(cur.real, cur.imag + v if rel else v); pts.append(cur)
        else:
            raise ValueError('SVG command ' + cmd)
    return polys


def logo_faces():
    """The logo's white areas (stripes and the '.*' mark): narrow shapes, so the
    debossed artwork has nothing wider than a stripe to span on the bed."""
    import xml.etree.ElementTree as ET
    root = ET.parse(LOGO_SVG).getroot()
    k = LOGO_W / 20.0
    x0, y0 = ART_CX - LOGO_W / 2, LOGO_TOP
    P = lambda c: V(x0 + k * c.real, y0 - k * c.imag, 0)
    poly = lambda pts: Part.Face(Part.makePolygon([P(p) for p in pts] + [P(pts[0])]))
    sunk, marks = [], []
    for node in root.iter():
        tag = node.tag.split('}')[-1]
        style = dict(i.split(':', 1) for i in node.attrib.get('style', '').split(';') if ':' in i)
        white = style.get('fill', '').lower() == '#ffffff'
        if tag == 'rect' and white:
            x, y, w, h = [float(node.attrib[a]) for a in ('x', 'y', 'width', 'height')]
            sunk.append(poly([complex(x, y), complex(x + w, y), complex(x + w, y + h), complex(x, y + h)]))
        elif tag == 'path' and white:
            marks += [poly(p) for p in _svg_path(node.attrib['d'])]
    s = sunk[0]
    for f in sunk[1:] + marks:
        s = s.fuse(f)
    return s.removeSplitter()


def _text_block(s, font, cap_h, x, cy, align='left'):
    """Single-line bold text face compound scaled to cap height `cap_h`, centred at `cy`."""
    chars = Part.makeWireString(s, font, 10.0, 0)
    fs = [f for ch in chars for f in _faces(ch)]
    comp = Part.makeCompound(fs)
    cap = Part.makeCompound([f for f in _faces(Part.makeWireString('H', font, 10.0, 0)[0])]).BoundBox.YMax
    k = cap_h / cap
    comp = comp.copy()
    comp.scale(k)
    b = comp.BoundBox
    dx = x - (b.XMin + b.XMax) / 2 if align == 'center' else x - b.XMin
    dy = cy - (b.YMin + b.YMax) / 2
    comp.translate(V(dx, dy, 0))
    return comp


def _poly_face(pts):
    return Part.Face(Part.makePolygon([V(px, py, 0) for px, py in pts] + [V(pts[0][0], pts[0][1], 0)]))


def _bolt_icon(cx, cy, h=6.4):
    """Bold geometric lightning bolt centred at (cx, cy)."""
    # normalized coords in [-0.30..0.30] x [-0.50..0.50]
    pts = [
        (0.06, 0.50),
        (-0.30, -0.04),
        (-0.02, -0.04),
        (-0.14, -0.50),
        (0.30, 0.08),
        (0.02, 0.08),
    ]
    return _poly_face([(cx + px * h, cy + py * h) for px, py in pts])


def _arrow_h(x0, x1, cy, shaft_h=1.05, head_w=1.8, head_h=2.5):
    """Horizontal arrow from x0 (tail) to x1 (tip)."""
    d = 1.0 if x1 > x0 else -1.0
    hx = x1 - d * head_w
    sh, hh = shaft_h / 2.0, head_h / 2.0
    pts = [
        (x0, cy - sh),
        (hx, cy - sh),
        (hx, cy - hh),
        (x1, cy),
        (hx, cy + hh),
        (hx, cy + sh),
        (x0, cy + sh),
    ]
    return _poly_face(pts)


def port_mark_faces():
    """High-contrast port numbers (right) and power/data indicators (left) on the top face."""
    font = _bold_font(MARK_WEIGHT)
    out = []
    # Right side: four downstream ports (J9=2, J5=1, J11=3, J7=4) + edge pointer triangles
    for y, label in zip(PORTS_R, PORT_NUMS_R):
        out.append(_text_block(label, font, PORT_NUM_H, PORT_NUM_X, y, align='center'))
        out.append(_poly_face([(31.2, y - 1.4), (33.1, y), (31.2, y + 1.4)]))
    # Left top (J2, y=+12.5): bold lightning bolt + bold PWR (aligned with DATA below, clear of logo)
    py = PORTS_L[0]
    out.append(_bolt_icon(-30.4, py, h=6.6))
    out.append(_text_block('PWR', font, PORT_LABEL_H, -26.8, py, align='left'))
    # Left bottom (J1, y=-12.5): bidirectional data arrows + bold DATA (shifted to y=-13.8 to clear D1 LED)
    dy = -13.8
    out.append(_arrow_h(-32.8, -28.0, dy + 1.45, shaft_h=1.0, head_w=1.7, head_h=2.3))
    out.append(_arrow_h(-28.0, -32.8, dy - 1.45, shaft_h=1.0, head_w=1.7, head_h=2.3))
    out.append(_text_block('DATA', font, PORT_LABEL_H, -26.8, dy, align='left'))
    return out


def check(shape, name, log):
    ok = shape.isValid() and len(shape.Solids) == 1
    b = shape.BoundBox
    log("%s: valid=%s solids=%d volume=%.0f mm3 box=%.2f x %.2f x %.2f" % (
        name, shape.isValid(), len(shape.Solids), shape.Volume,
        b.XLength, b.YLength, b.ZLength))
    if not ok:
        raise RuntimeError(name + " is not one valid solid")
