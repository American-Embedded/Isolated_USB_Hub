# Case base: the shell under the board; the screws go in through it.
# Run: QT_QPA_PLATFORM=offscreen freecad mech/case_base.py   (from the project root)
import os, sys
sys.path.insert(0, 'mech')
import FreeCAD as App, Part, Mesh, MeshPart
import case_geom as g

COLOUR = (0.36, 0.18, 0.44)
log = open('mech/case_base.log', 'w')
def say(s): log.write(s + '\n'); log.flush()
try:
    shape = g.build_base()
    # saved in print orientation: flat outer face on the bed, open side up
    m = App.Matrix(); m.move(App.Vector(0, 0, g.BASE_T))
    shape = shape.transformed(m, True)
    g.check(shape, 'case_base', say)
    doc = App.newDocument('case_base')
    o = doc.addObject('Part::Feature', 'case_base'); o.Shape = shape
    doc.recompute()
    doc.saveAs('mech/case_base.FCStd')
    if App.GuiUp:
        import ImportGui
        o.ViewObject.ShapeColor = COLOUR
        ImportGui.export([o], 'mech/case_base.step')
    else:
        shape.exportStep('mech/case_base.step')
    MeshPart.meshFromShape(Shape=shape, LinearDeflection=0.02, AngularDeflection=0.2).write('mech/case_base.stl')
    say('ok')
except Exception as e:
    import traceback; say(traceback.format_exc())
log.close()
os._exit(0)
