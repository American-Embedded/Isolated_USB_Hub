# Assembly: top, board (components up), base, as the case sits in use.
# Run: QT_QPA_PLATFORM=offscreen freecad mech/case_assembly.py   (from the project root)
import os, sys
sys.path.insert(0, 'mech')
import FreeCAD as App, Part
import case_geom as g

EXPLODE = float(os.environ.get('CASE_EXPLODE', '0'))   # mm between the parts
OUT = 'mech/case_assembly' + ('_exploded' if EXPLODE else '')
log = open(OUT + '.log', 'w')
def say(s): log.write(s + '\n'); log.flush()
try:
    import ImportGui
    App.ParamGet("User parameter:BaseApp/Preferences/Mod/Import").SetInt("ImportMode", 0)
    doc = App.newDocument('case_assembly')
    flip = App.Rotation(App.Vector(1, 0, 0), 180)
    ImportGui.insert('mech/board.step', doc.Name)
    doc.recompute()
    to_origin = App.Placement(App.Vector(-g.BOARD_CX, g.BOARD_CY, 0), App.Rotation())
    move = to_origin
    # flatten the board to plain solids with their placement baked in: STEP
    # readers differ on nested placements
    flat = []
    for o in list(doc.Objects):
        if o.TypeId == 'Part::Feature' and not o.Shape.isNull():
            sh = o.Shape.copy(); sh.Placement = App.Placement()
            sh = sh.transformed(move.multiply(o.getGlobalPlacement()).Matrix, True)
            flat.append((o.Label, sh, o.ViewObject.ShapeColor, o.ViewObject.DiffuseColor))
    for o in [o for o in doc.Objects if not o.InList]:
        o.removeObjectsFromDocument() if hasattr(o, 'removeObjectsFromDocument') else None
        doc.removeObject(o.Name)
    for label, sh, col, cols in flat:
        f = doc.addObject('Part::Feature', 'board_part'); f.Label = label
        f.Shape = sh
        f.ViewObject.ShapeColor = col
        if len(cols) == len(f.Shape.Faces):
            f.ViewObject.DiffuseColor = cols
    up = App.Vector(0, 0, EXPLODE)
    top = doc.addObject('Part::Feature', 'case_top'); top.Shape = g.build_top().translated(up)
    base = doc.addObject('Part::Feature', 'case_base'); base.Shape = g.build_base().translated(up * -1)
    doc.recompute()
    top.ViewObject.ShapeColor = (0.45, 0.20, 0.55)
    base.ViewObject.ShapeColor = (0.36, 0.18, 0.44)
    doc.saveAs(OUT + '.FCStd')
    ImportGui.export([o for o in doc.Objects if not o.InList], OUT + '.step')
    say('ok')
except Exception as e:
    import traceback; say(traceback.format_exc())
log.close()
os._exit(0)
