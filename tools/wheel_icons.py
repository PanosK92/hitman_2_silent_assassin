"""Renders the equipment wheel's icons to resources/wheel_icons.png.

Blender background script. Run with -P tools/wheel_icons.py -- <folder with the weapon .blend files> [output.png].
Every item is one 2:1 cell, light grey on transparent, in the order of the Icon list in src/wheel.cpp.
Items without a weapon model are built here from simple shapes.
"""
from math import cos, pi, radians, sin, tau
from pathlib import Path
import sys
import bpy
import numpy as np
from mathutils import Matrix, Vector

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here / 'weapons'))
sys.dont_write_bytecode = True
import extras
from melee import loft, oval, pin, profile, rod, wire_handle

cell_w, cell_h, columns = 560, 280, 8


def moved(build, matrix):
    before = set(bpy.data.objects)
    build()
    bpy.context.view_layer.update()
    for obj in set(bpy.data.objects) - before:
        obj.matrix_world = matrix @ obj.matrix_world


def at(x=0, y=0, z=0, turn=0, axis='Y'):
    return Matrix.Translation((x, y, z)) @ Matrix.Rotation(radians(turn), 4, axis)


def box(x, z, w, h, depth, bevel=1, y=0):
    return profile('Box', [(x-w/2, z-h/2), (x+w/2, z-h/2), (x+w/2, z+h/2), (x-w/2, z+h/2)], depth, 'steel', bevel, y)


def rounded(x, z, w, h, r, depth, bevel=.6, y=0):
    points = []
    for cx, cz, start in ((x+w/2-r, z+h/2-r, 0), (x-w/2+r, z+h/2-r, 90), (x-w/2+r, z-h/2+r, 180), (x+w/2-r, z-h/2+r, 270)):
        points += [(cx + r*cos(radians(start+i*15)), cz + r*sin(radians(start+i*15))) for i in range(7)]
    return profile('Rounded', points, depth, 'steel', bevel, y)


def tube(points, radius, closed=False):
    curve = bpy.data.curves.new('Tube', 'CURVE')
    curve.dimensions = '3D'
    curve.bevel_depth = radius
    curve.bevel_resolution = 6
    curve.resolution_u = 24
    spline = curve.splines.new('BEZIER')
    spline.bezier_points.add(len(points) - 1)
    spline.use_cyclic_u = closed
    for point, co in zip(spline.bezier_points, points):
        point.co = co
        point.handle_left_type = point.handle_right_type = 'AUTO'
    obj = bpy.data.objects.new('Tube', curve)
    bpy.context.collection.objects.link(obj)
    return obj


def ring(x, z, r, thickness, y=0):
    bpy.ops.mesh.primitive_torus_add(location=(x, y, z), rotation=(pi/2, 0, 0), major_radius=r, minor_radius=thickness,
                                     major_segments=96, minor_segments=20)
    bpy.ops.object.shade_smooth()


def disc(x, z, r, depth, bevel=.6, y=0):
    return profile('Disc', [(x + r*cos(i*tau/64), z + r*sin(i*tau/64)) for i in range(64)], depth, 'steel', bevel, y)


def upright(sections, steps=48):
    # Turned shape standing on its base: height, radius.
    obj = oval('Turned', [(z, r, r, 0) for z, r in sections], 'steel', .3, steps)
    obj.rotation_euler.y = -pi/2
    return obj


def binoculars():
    # Seen from above, eyepieces at the top.
    for side in (-1, 1):
        profile('Prism', [(side*7, 12), (side*7, -12), (side*13, -17), (side*33, -17), (side*37, -10), (side*37, 9), (side*29, 17), (side*12, 17)],
                21, 'steel', 3)
        moved(lambda: upright([(0, 15.5), (3, 17), (7, 17), (8, 15), (24, 14), (38, 11.5)]), at(side*23, 0, -50))
        moved(lambda: upright([(0, 9), (12, 9), (13, 11.5), (24, 12), (26, 10.5)]), at(side*21, 0, 15))
    box(0, 0, 18, 8, 9, 2)
    moved(lambda: upright([(0, 4.5), (12, 4.5), (13, 7), (22, 7), (23, 5.5)]), at(0, 0, 0))
    for i in range(12):
        a = i*tau/12
        moved(lambda: upright([(0, .7), (8, .7)], 8), at(7*sin(a), 7*cos(a), 13.5))


def lockpick():
    # A hooked pick and a tension wrench, fanned from a common ring.
    def pick():
        profile('Handle', [(0, -3.6), (3, -5), (40, -4), (46, -2), (46, 2), (40, 4), (3, 5), (0, 3.6)], 2.4, 'steel', .7)
        profile('Shaft', [(44, -1.6), (96, -1.2), (100, .8), (101, 5.5), (98.4, 6), (96.6, 2.2), (94, 1.3), (44, 1.6)], 1.6, 'steel', .35)
        for i in range(5):
            box(14 + i*5, 0, 1.4, 6, 3, .3)
    def rake():
        profile('Handle', [(0, -3.6), (3, -5), (40, -4), (46, -2), (46, 2), (40, 4), (3, 5), (0, 3.6)], 2.4, 'steel', .7)
        teeth = [(70 + i*5, 1.5 + 3.2*(i % 2)) for i in range(6)]
        profile('Shaft', [(44, -1.6), (98, -1.4), (100, .4)] + teeth[::-1] + [(66, 1.5), (44, 1.6)], 1.6, 'steel', .3)
    def wrench():
        profile('Wrench', [(0, -1.8), (76, -1.8), (76, -15), (80, -15), (80, 1.8), (0, 1.8)], 2.2, 'steel', .5)
    moved(pick, at(0, -3, 0, -24))
    moved(rake, at(0, 0, 0, 0))
    moved(wrench, at(0, 3, 0, 24))
    ring(-6, 0, 8, 1.3)


def key():
    ring(-24, 0, 14, 4.2)
    ring(-24, 0, 7.5, 1.6)
    moved(lambda: rod('Shank', -10, 56, 3.6, 'steel', .4, 32), at())
    for x in (-9, -4, 34):
        rod('Collar', x, x+3, 5.4, 'steel', .6, 32)
    profile('Bit', [(38, 0), (38, -17), (43, -17), (43, -12), (46, -12), (46, -17), (53, -17), (53, 0)], 3.4, 'steel', .5)


def keycard():
    rounded(0, 0, 86, 54, 5, 1.6, .5)
    box(0, 15, 86, 9, 2.1, .1)
    rounded(-26, -6, 15, 12, 2, 2.6, .3)
    for z in (-3, -6, -9):
        box(-26, z, 14, .7, 3, .1)
    for x, z, w in ((14, -4, 40), (14, -11, 40), (4, -18, 20)):
        box(x, z, w, 2.4, 2.3, .2)


def phone():
    rounded(0, 0, 30, 78, 7, 12, 2.6)
    rounded(0, 19, 23, 22, 2, 13, .6)
    rounded(0, 19, 20, 19, 1, 11.2, .3, -1.6)
    moved(lambda: upright([(0, 3), (3, 3), (4, 2.4), (22, 2.2), (23, 1.4)]), at(10, 0, 37))
    for row in range(4):
        for column in range(3):
            rounded((column-1)*7.6, -4 - row*8, 6, 5, 2, 14, .6)
    for i in range(3):
        box(0, 34.5 - i*1.8, 8, .8, 13, .2)


def device():
    rounded(0, 0, 92, 54, 6, 14, 2)
    rounded(-14, 4, 52, 34, 2, 15.4, .5)
    for i in range(5):
        box(-32 + i*9, -4 + 3*(i % 3), 4, 8 + 6*(i % 3), 17, .3)
    for i in range(3):
        disc(30, 14 - i*13, 4.4, 17.5, .9)
    box(-14, -20, 40, 3, 15.4, .3)
    moved(lambda: upright([(0, 2.6), (20, 2), (21, 3), (24, 3)]), at(36, 0, 26))


def goggles():
    profile('Housing', [(-40, -9), (-34, -17), (-9, -17), (0, -9), (9, -17), (34, -17), (40, -9), (40, 10), (33, 17), (-33, 17), (-40, 10)],
            20, 'steel', 3)
    for side in (-1, 1):
        for r, depth in ((14.5, 34), (11.5, 40)):
            disc(side*20, 0, r, depth, 1.2)
        disc(side*20, 0, 8, 41, .4)
        ring(side*20, 0, 9.5, 1.1, -20.5)
        tube([(side*38, 6, 4), (side*50, 8, 6), (side*56, 14, 2)], 4)
    box(0, 19, 16, 8, 14, 1.5)


def flashlight():
    oval('Torch', [(-50, 8, 8, 0), (-47, 9.5, 9.5, 0), (-38, 9.5, 9.5, 0), (-37, 8.6, 8.6, 0), (18, 8.6, 8.6, 0), (30, 14, 14, 0), (32, 15.5, 15.5, 0),
                   (45, 15.5, 15.5, 0), (47, 14.5, 14.5, 0)], 'steel', .7, 48)
    for i in range(14):
        rod('Grip', -34 + i*3, -32.6 + i*3, 9.4, 'steel', .3, 48)
    for x in (34, 38, 42):
        rod('Bezel', x, x+1.4, 16.2, 'steel', .3, 48)
    rounded(12, 9, 8, 4, 1.5, 6, .6)


def document():
    def sheet():
        profile('Sheet', [(-24, -33), (24, -33), (24, 22), (13, 33), (-24, 33)], 1.2, 'steel', .2)
        profile('Fold', [(13, 33), (13, 22), (24, 22)], 2.6, 'steel', .3)
        for i, w in enumerate((22, 36, 36, 30, 36, 36, 20)):
            box(-18 + w/2, 22 - i*7.4, w, 2, 1.9, .2)
    moved(sheet, at(-5, 4, 1, -9))
    moved(sheet, at(4, 0, 0, 5))


def package():
    box(0, 0, 60, 40, 44, 1.2)
    box(0, 0, 9, 41, 45.4, .4)
    box(0, 0, 61.4, 6, 45.4, .4)


def bottle():
    upright([(0, 12), (1.5, 14), (52, 14), (60, 11.5), (68, 5.6), (84, 5), (85, 6.2), (89, 6.2), (90, 5.6), (99, 5.6), (100, 4.8)])
    upright([(14, 14.7), (15, 15), (43, 15), (44, 14.7)])


def glass():
    upright([(0, 17), (1.5, 17.5), (4, 8), (7, 2.2), (34, 1.9), (39, 4), (50, 12), (66, 15.5), (88, 13.4)])


def lighter():
    rounded(0, -10, 34, 40, 2.6, 13, 1.4)
    moved(lambda: rounded(17, 10.5, 34, 21, 2.6, 13, 1.4), at(17, 0, 10.5, 62) @ at(0, 0, 0))
    rounded(-3, 17, 21, 15, 1.4, 9, .7)
    disc(9, 19, 6, 6, .8)
    for x in (-9, -3, 3):
        for z in (14, 20):
            disc(x, z, 1.5, 10, .1)
    profile('Flame', [(-3, 26), (-9, 34), (-8, 42), (-2, 53), (0, 45), (5, 40), (6, 33), (2, 26)], 5, 'steel', 1.6)


def camera():
    rounded(0, 0, 76, 48, 6, 26, 3)
    for r, depth in ((18, 36), (15, 44), (11, 45)):
        disc(-3, -3, r, depth, 1)
    ring(-3, -3, 13, 1.2, -22.4)
    rounded(24, 17, 18, 10, 2, 30, .8)
    disc(-28, 17, 4.5, 29, .8)
    rounded(-24, 27, 16, 6, 1.6, 14, .9)


def plate():
    # A covered dish.
    upright([(0, 38), (1.6, 46), (3.4, 47), (4.2, 45)])
    upright([(5, 38), (7, 38.6), (16, 36.5), (25, 31), (32, 22), (36, 11), (37.4, 4)])
    upright([(37, 2.4), (40, 2.4), (41, 4.6), (45, 5), (47, 3.4)])


def briefcase():
    rounded(0, -5, 92, 60, 5, 24, 2)
    box(0, 7, 92.6, 1.4, 24.8, .3)
    tube([(-15, 0, 24), (-14, 0, 35), (0, 0, 38), (14, 0, 35), (15, 0, 24)], 2.8)
    for side in (-1, 1):
        rounded(side*28, 7, 11, 9, 1.4, 27, .6)
        disc(side*28, 5, 2, 28, .3)
        box(side*15, 25, 7, 4, 10, .8)
        for z in (-32, 22):
            rounded(side*42, z, 9, 7, 2, 25.4, .6)


def money():
    def wad():
        rounded(0, 0, 80, 36, 1.5, 9, .4)
        rounded(0, 0, 72, 29, 1, 9.7, .2)
        disc(0, 0, 10, 10.4, .3)
        box(26, 0, 9, 37, 10.6, .3)
        box(-26, 0, 9, 37, 10.6, .3)
    moved(wad, at(-7, 12, 10, -9))
    moved(wad, at(4, 0, -6, 7))


def fiber_wire():
    for side in (-1, 1):
        moved(wire_handle, at(side*78, 0, -66, -90) @ at(0, 0, 0))
    tube([(-78, 0, -16), (-83, 0, 28), (-46, 0, 58), (0, 0, 30), (46, 0, 58), (83, 0, 28), (78, 0, -16)], 1.9)


def rosary():
    # A hanging loop of beads with a cross.
    count = 34
    for i in range(count):
        a = tau*(i + .5)/count
        x, z = 46*sin(a), 34 + 40*cos(a)
        z -= 12*max(0, -cos(a))**6
        extras.bead(x, 0, z, 4.3 if i % 6 else 5.4, 'steel')
    for z in (-26, -35, -44):
        extras.bead(0, 0, z, 4.2, 'steel')
    profile('Cross', [(-3.6, -86), (3.6, -86), (3.6, -65), (14, -65), (14, -58), (3.6, -58), (3.6, -48), (-3.6, -48), (-3.6, -58), (-14, -58),
                      (-14, -65), (-3.6, -65)], 5, 'steel', 1)


def spun(degrees, about, x, y, z):
    pivot = Matrix.Translation((x, y, z))
    return pivot @ Matrix.Rotation(radians(degrees), 4, about) @ pivot.inverted()


# Every part is modelled around its own origin. These put the moving parts back on the weapon and turn all barrels to +x.
parts = {
    'beretta_slide': at(1.5, 0, 10.69),
    'beretta_sd': at(21, 0, 11.3),
    'baller_slide': at(2.3, -.3, 9.57),
    'baller_sd': at(20.8, -.3, 10.05),
    'eagle_slide': at(2.75, -.18, 10.7),
    'psm_slide': at(1.05, 0, 7.705),
    'cylinder': at(18.7, 0, 8.18, 180, 'Z'),
    'sawn_barrels': at(23.06, 0, 4.93),
    'shotgun_barrels': at(22.01, .03, 5.119) @ at(turn=4.3609) @ at(23.06, 0, 4.93),
    'spas_guard': at(28, 0, 11.6, 90, 'X'),
    'mp5': at(67.21, 0, 0, 180, 'Z'),
    'mp5_mag': at(67.21, 0, 0, 180, 'Z') @ at(21.9, 0, -4.6) @ spun(180, 'Z', 2.985, 0, 8.305) @ spun(180, 'Y', 2.985, 0, 8.305),
    'mp5sd_mag': at(50.04, 0, -4.6) @ spun(180, 'Y', 2.985, 0, 8.305),
    'uzi_mag': at(41.05, -.085, -7.2),
    'aksu_mag': at(33.7, .105, 14.2) @ spun(180, 'Y', 13.05, 0, 0),
    'm4_mag': at(36.8, 0, -.4) @ spun(180, 'X', 3.36, 0, 5.3),
    'dragunov': at(123.864, 0, 24.102, 180),
    'dragunov_mag': at(46, 0, 2.5) @ at(0, 0, 10.361, 180, 'X'),
    'wa2000': at(0, 0, 25.736, 180, 'X'),
}


def weapon(*names, turn=0, pair=False):
    def part(name):
        path = next((p for p in (blends / (name + '.blend'), blends / (name.split('_')[0] + '.blend')) if p.exists()))
        with bpy.data.libraries.load(str(path)) as (source, target):
            target.objects = [name]
        bpy.context.collection.objects.link(target.objects[0])

    def build():
        for name in names:
            moved(lambda: part(name), parts.get(name, Matrix()))
    if pair:
        return lambda: (moved(build, at(-5, 8, 3.4)), moved(build, at(5, 0, -3.4)))
    return lambda: moved(build, at(turn=turn))

def turned(build, turn):
    return lambda: moved(build, at(turn=turn))


# Name, builder, and the camera's turn around and above the item.
icons = [
    ('beretta', weapon('beretta', 'beretta_slide'), 0, 0),
    ('beretta_sd', weapon('beretta', 'beretta_slide', 'beretta_sd'), 0, 0),
    ('ballers', weapon('baller', 'baller_slide', pair=True), 0, 0),
    ('ballers_sd', weapon('baller', 'baller_slide', 'baller_sd', pair=True), 0, 0),
    ('eagle', weapon('eagle', 'eagle_slide'), 0, 0),
    ('python', weapon('python', 'cylinder'), 0, 0),
    ('psm', weapon('psm', 'psm_slide'), 0, 0),
    ('ruger', weapon('ruger'), 0, 0),
    ('sawn', weapon('sawn', 'sawn_barrels'), 0, 0),
    ('shotgun', weapon('shotgun', 'shotgun_barrels'), 0, 0),
    ('spas12', weapon('spas12', 'spas_guard'), 0, 0),
    ('mp5', weapon('mp5', 'mp5_mag'), 0, 0),
    ('mp5sd', weapon('mp5sd', 'mp5sd_mag'), 0, 0),
    ('uzi', weapon('uzi', 'uzi_mag'), 0, 0),
    ('aksu', weapon('aksu', 'aksu_mag'), 0, 0),
    ('m4', weapon('m4', 'm4_mag'), 0, 0),
    ('m60', weapon('m60'), 0, 0),
    ('r93', weapon('r93'), 0, 0),
    ('dragunov', weapon('dragunov', 'dragunov_mag'), 0, 0),
    ('wa2000', weapon('wa2000'), 0, 0),
    ('custom', weapon('custom'), 0, 0),
    ('barrett', weapon('barrett'), 0, 0),
    ('crossbow', weapon('crossbow'), 24, 24),
    ('kitchen', weapon('kitchen', turn=-24), 0, 0),
    ('combat', weapon('combat', turn=-24), 0, 0),
    ('scalpel', weapon('scalpel', turn=-24), 0, 0),
    ('katana', weapon('katana', turn=-18), 0, 0),
    ('axe', weapon('axe', turn=-24), 0, 0),
    ('golf', weapon('golf', turn=-20), 0, 0),
    ('chloroform', weapon('chloroform', turn=-90), 0, 0),
    ('fiber_wire', fiber_wire, 0, 0),
    ('rosary', rosary, 0, 0),
    ('syringe', turned(extras.syringe, -24), 0, 0),
    ('poison', weapon('poison', turn=-90), 0, 0),
    ('smoke', weapon('smoke', turn=-90), 0, 0),
    ('remote', weapon('remote', turn=0), 0, 62),
    ('remote_case', weapon('remote_case'), 28, 28),
    ('car_case', weapon('car_case'), 28, 28),
    ('binoculars', binoculars, 0, 0),
    ('lockpick', lockpick, 0, 0),
    ('key', turned(key, -24), 0, 0),
    ('keycard', keycard, 18, 14),
    ('phone', phone, 18, 8),
    ('device', device, 18, 12),
    ('goggles', goggles, 18, 10),
    ('flashlight', turned(flashlight, -24), 0, 0),
    ('document', document, 0, 0),
    ('package', package, 32, 24),
    ('bottle', bottle, 0, 0),
    ('glass', glass, 0, 0),
    ('lighter', lighter, 14, 6),
    ('camera', camera, 18, 10),
    ('plate', plate, 0, 8),
    ('briefcase', briefcase, 18, 10),
    ('money', money, 10, 10),
]


def setup():
    scene = bpy.context.scene
    scene.render.engine = 'BLENDER_WORKBENCH'
    scene.render.resolution_x, scene.render.resolution_y = cell_w, cell_h
    scene.render.film_transparent = True
    scene.render.image_settings.file_format = 'PNG'
    scene.render.image_settings.color_mode = 'RGBA'
    scene.view_settings.view_transform = 'Standard'
    scene.display.render_aa = '32'
    shading = scene.display.shading
    shading.light = 'STUDIO'
    shading.color_type = 'SINGLE'
    shading.single_color = (.86, .86, .86)
    shading.show_specular_highlight = True
    shading.show_cavity = True
    shading.cavity_type = 'BOTH'
    shading.cavity_ridge_factor = 1.1
    shading.cavity_valley_factor = 1.8
    shading.curvature_ridge_factor = 1.2
    shading.curvature_valley_factor = 1.6
    data = bpy.data.cameras.new('Camera')
    data.type = 'ORTHO'
    data.clip_end = 5000
    camera = bpy.data.objects.new('Camera', data)
    scene.collection.objects.link(camera)
    scene.camera = camera
    return scene, camera


def frame(camera, around, above):
    bpy.context.view_layer.update()
    rotation = Matrix.Rotation(radians(around), 4, 'Z') @ Matrix.Rotation(radians(90 - above), 4, 'X')
    inverse = rotation.inverted()
    deps = bpy.context.evaluated_depsgraph_get()
    low, high = Vector((1e9,)*3), Vector((-1e9,)*3)
    for obj in bpy.context.scene.objects:
        if obj.type not in ('MESH', 'CURVE'):
            continue
        evaluated = obj.evaluated_get(deps)
        mesh = evaluated.to_mesh()
        points = np.empty(len(mesh.vertices)*3, np.float32)
        mesh.vertices.foreach_get('co', points)
        evaluated.to_mesh_clear()
        transform = np.array(inverse @ obj.matrix_world)
        points = points.reshape(-1, 3) @ transform[:3, :3].T + transform[:3, 3]
        low = Vector(map(min, low, points.min(0)))
        high = Vector(map(max, high, points.max(0)))
    size = high - low
    # Fill the cell, but keep compact items from looking heavier than the long guns.
    camera.data.ortho_scale = max(size.x/.95, size.y*cell_w/cell_h/.9)
    middle = (low + high)/2
    camera.matrix_world = rotation @ Matrix.Translation((middle.x, middle.y, high.z + 100))


if __name__ == '__main__':
    arguments = sys.argv[sys.argv.index('--') + 1:]
    blends = Path(arguments[0]).resolve()
    output = Path(arguments[1]).resolve() if len(arguments) > 1 else here.parent / 'resources' / 'wheel_icons.png'
    scene, camera = setup()
    rows = (len(icons) + columns - 1)//columns
    sheet = np.zeros((rows*cell_h, columns*cell_w, 4), np.float32)
    single = output.with_name('cell.png')
    for index, (name, build, around, above) in enumerate(icons):
        for obj in list(bpy.data.objects):
            if obj != camera:
                bpy.data.objects.remove(obj, do_unlink=True)
        build()
        frame(camera, around, above)
        scene.render.filepath = str(single)
        bpy.ops.render.render(write_still=True)
        image = bpy.data.images.load(str(single))
        pixels = np.empty(cell_w*cell_h*4, np.float32)
        image.pixels.foreach_get(pixels)
        bpy.data.images.remove(image)
        row, column = index//columns, index % columns
        top = (rows - 1 - row)*cell_h
        cell = pixels.reshape(cell_h, cell_w, 4)
        cell[:, :, :3] = np.clip((cell[:, :, :3] - .12)*1.5, 0, 1)  # the lit edges reach white
        sheet[top:top+cell_h, column*cell_w:(column+1)*cell_w] = cell
    single.unlink()
    result = bpy.data.images.new('Icons', columns*cell_w, rows*cell_h, alpha=True)
    result.pixels.foreach_set(sheet.ravel())
    result.filepath_raw = str(output)
    result.file_format = 'PNG'
    result.save()
    print('Icons:', len(icons), output)
