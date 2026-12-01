# Area lights

An area light is a rectangular `Light` with `AREALIGHT` type. The rectangle lies
in local XZ and emits toward local +Y. Its half-width is `scale.x * area_ratio`;
its half-height is `scale.z`. Rotate it with the ordinary object transform.
The default emitter is two units wide and two units high, positioned at Z=4
and pointing downward. Negative transform scale also reverses the corresponding
rectangle axis and therefore its emitting side.

The Property Editor exposes power, shadow casting and aspect ratio. Transform
scale controls size. The radius row is hidden for area lights. Aspect edits use
`SetLightRatio` and a fine-grained reversible operation; existing optional
`area_ratio` serialization preserves old projects. The Add menu and
`neurus object add --type area-light` create the same scene light type. CLI
`object set --ratio 2` edits aspect ratio; position, rotation and scale use the
normal object commands. The GizmoPass outline matches the emitter rectangle and
shows a one-unit direction line from its center. It shares the other lights'
two-pixel lines and selection highlight color.

Editor publishes owned rectangle half-axes in light snapshots and upload
requests. Renderer converts these values to a 64-byte std140 area-light record,
stored in LightingCache at binding 12. Bindings 13 and 14 provide the two LTC
textures as external graph resources. LightingPass uses the OpenGL LTC fit:
polygon edge integration, inverse GGX matrix, Fresnel amplitude, and horizon
clipping lookup. Back-facing and degenerate emitters contribute zero light.

BuiltInImages is a stateless CPU image recipe provider. Two four-channel PNG
caches store the exact IEEE-754 coefficient bytes and decode to 64 x 64 RGBA32F;
they do not pass through color-space conversion. LightingCache owns the uploaded
textures. See `res/images/README.md` for source attribution and the byte layout.

Area shadows share the existing point-light cubemap and temporal accumulation
pipeline and the four-light shadow-layer budget. Their sample offsets use the
same Halton sequence, mapped uniformly over the two rectangle half-axes, with
no offset normal to the light plane. Each sample renders a fresh depth cubemap
from its sampled world-space position, and the intensity pass uses that same
position without applying a second jitter. One sample produces a hard shadow;
accumulating samples produces the area penumbra. Light edits invalidate
accumulation through the existing Editor notification path.

Regression coverage includes decoded signed float coefficients, transformed
snapshot ownership, ratio undo/redo, front/back LTC lighting, single-sample
agreement with independently translated cubemap sources, and a 32-sample
rectangular soft-shadow reference image.
