# Case top: the shell over the components, with logo, lettering, LED tunnels and screw posts.
# Run: QT_QPA_PLATFORM=offscreen freecad mech/case_top.py   (from the project root)
import os, sys
sys.path.insert(0, 'mech')
import FreeCAD as App, Part, Mesh, MeshPart
import case_geom as g

COLOUR = (0.45, 0.20, 0.55)
log = open('mech/case_top.log', 'w')
def say(s): log.write(s + '\n'); log.flush()
try:
    shape = g.build_top()
    # saved in print orientation: flat outer face on the bed, open side up
    m = App.Matrix(); m.rotateX(3.141592653589793); m.move(App.Vector(0, 0, g.TOP_Z))
    shape = shape.transformed(m, True)
    g.check(shape, 'case_top', say)
    doc = App.newDocument('case_top')
    o = doc.addObject('Part::Feature', 'case_top'); o.Shape = shape
    doc.recompute()
    doc.saveAs('mech/case_top.FCStd')
    if App.GuiUp:
        import ImportGui
        o.ViewObject.ShapeColor = COLOUR
        ImportGui.export([o], 'mech/case_top.step')
    else:
        shape.exportStep('mech/case_top.step')
    MeshPart.meshFromShape(Shape=shape, LinearDeflection=0.02, AngularDeflection=0.2).write('mech/case_top.stl')
    say('ok')
except Exception as e:
    import traceback; say(traceback.format_exc())
log.close()
os._exit(0)
