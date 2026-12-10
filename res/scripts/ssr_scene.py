"""Prepare a mirror floor and colored objects; run ssr.py afterward to enable SSR.

Use in a new project. Existing meshes are hidden, not deleted; the scene edits
are undoable as one script run. The default project's light is reused.
"""

import neurus


def material(mesh, color, metallic, roughness):
    mesh.shader.create()
    fragment = mesh.shader.fragment
    source = fragment.code
    end = source.rfind("}")
    # The default G-buffer main is last; append overrides without depending on
    # the shader generator's number formatting or whitespace.
    fragment.code = source[:end] + (
        f"\ngAlbedo = vec4({color[0]}, {color[1]}, {color[2]}, 1.0);\n"
        f"gMetallicRoughness = vec4({metallic}, {roughness}, 0.0, 1.0);\n"
    ) + source[end:]
    fragment.compile()


for mesh in neurus.scene.meshes:
    mesh.visible = False
for previous_camera in neurus.scene.cameras:
    previous_camera.visible = False

floor = neurus.scene.import_mesh("res/obj/plane.obj", name="SSR Mirror")
floor.scale = (3.0, 1.0, 1.0)
material(floor, (0.85, 0.85, 0.85), 1.0, 0.06)

panel = neurus.scene.import_mesh("res/obj/plane.obj", name="SSR Red Panel")
panel.scale = (0.85, 0.25, 1.0)
panel.rotation = (90.0, 0.0, 0.0)
panel.position = (-0.65, 1.2, 1.0)
material(panel, (0.9, 0.025, 0.015), 0.0, 0.75)

sphere = neurus.scene.import_mesh("res/obj/sphere.obj", name="SSR Blue Sphere")
sphere.scale = (0.09, 0.09, 0.09)
sphere.position = (1.35, 0.5, 0.67)
material(sphere, (0.025, 0.12, 0.9), 0.0, 0.75)

for light in neurus.scene.lights:
    light.position = (0.0, -2.0, 4.0)
    light.power = 18.0

camera = neurus.scene.add_camera(name="SSR Camera")
camera.position = (2.4, -5.0, 2.8)
camera.fov = 52.0
camera.is_active = True
neurus.render.config.debug_draw = False
neurus.render.config.gamma = 2.2
neurus.scene.clear_selection()
