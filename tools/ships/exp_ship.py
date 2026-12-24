"""blender -b X.blend -P exp_ship.py -- out.pickle target_tris
Per mesh object: world-space, triangulated, decimated; per-corner verts/normals/uvs; diffuse image pixels."""
import bpy, bmesh, sys, pickle
import numpy as np
out = sys.argv[sys.argv.index('--') + 1]; target = int(sys.argv[sys.argv.index('--') + 2])
dg = bpy.context.evaluated_depsgraph_get()
objs = [o for o in bpy.data.objects if o.type == 'MESH' and len(o.data.polygons) > 0]
def tri_count(o):
    return sum(len(p.vertices) - 2 for p in o.data.polygons)
total = sum(tri_count(o) for o in objs)
ratio = min(1.0, target / total)
print('total tris', total, 'ratio', ratio)
res = []
imgcache = {}
def getimg(mat):
    if not mat or not mat.node_tree: return None
    for n in mat.node_tree.nodes:
        if n.type == 'TEX_IMAGE' and n.image and 'specular' not in n.image.name.lower():
            return n.image
    return None
for o in objs:
    if o.hide_render or o.hide_get(): pass
    ob = o.evaluated_get(dg)
    me = bpy.data.meshes.new_from_object(ob)
    me.transform(o.matrix_world)
    bm = bmesh.new(); bm.from_mesh(me); bmesh.ops.triangulate(bm, faces=bm.faces[:]); bm.to_mesh(me); bm.free()
    nt = len(me.polygons)
    img = getimg(o.data.materials[0] if o.data.materials else None)
    r = ratio if nt > 40 else 1.0
    tmp = bpy.data.objects.new('t', me); bpy.context.scene.collection.objects.link(tmp)
    if r < 1.0:
        m = tmp.modifiers.new('d', 'DECIMATE'); m.decimate_type = 'COLLAPSE'; m.ratio = max(r, 0.02); m.use_collapse_triangulate = True
        bpy.context.view_layer.update()
        me2 = bpy.data.meshes.new_from_object(tmp.evaluated_get(bpy.context.evaluated_depsgraph_get()))
    else:
        me2 = me
    me2.calc_loop_triangles()
    uvl = me2.uv_layers.active
    V, N, UV, T = [], [], [], []
    for lt in me2.loop_triangles:
        base = len(V)
        for li, vi in zip(lt.loops, lt.vertices):
            V.append(tuple(me2.vertices[vi].co)); N.append(tuple(me2.vertices[vi].normal))
            UV.append(tuple(uvl.data[li].uv) if uvl else (0.0, 0.0))
        T.append((base, base + 1, base + 2))
    d = dict(name=o.name, verts=V, normals=N, uvs=[UV], tris=T, glows=False, colour=(0.6, 0.6, 0.6))
    if img is not None:
        if img.name not in imgcache:
            w, h = img.size; px = np.array(img.pixels[:], np.float32).reshape(h, w, 4)[::-1, :, :3]  # top row first
            imgcache[img.name] = ((h, w), (np.clip(px, 0, 1) * 255 + 0.5).astype(np.uint8).tobytes())
        d['image'] = imgcache[img.name]; d['imgname'] = img.name
    res.append(d)
    print('%-22s %6d -> %5d  img=%s' % (o.name, nt, len(me2.polygons), img.name if img else None))
pickle.dump(res, open(out, 'wb'))
