# Animated sensor rigs

An external recorder can attach a rigid body to an animated character, render calibrated camera rays and stream the body's world pose on a virtual clock. Origins v1.62 supplies the `face` anchor in Discovery Tour. Its origin is the midpoint of the animated eyes, with orientation from the evaluated head joint. The basis is right, down, forward. Translation uses world metres. The original head motion is retained, including movement during locomotion.

## Capture contract

Start a Quiver lab with a fixed virtual clock, the D3D11 renderer and frame generation off. Choose the rate so each camera period is an integral number of game presents. The client checks that the clock is engaged, has the requested rate, and stays on the exact tick grid with unchanged creep, escape and overrun counters. Capture samples one pose from the game per present. Extra renders for other views consume wall time without advancing the game.

Within the active run directory, create a fresh session subdirectory with an ASCII alphanumeric, hyphen or underscore name. Write `config` and `rays`, then atomically publish a `rig.request` file containing the session name. Run one capture at a time. The text configuration is whitespace separated.

```text
PHAROS_RIG_1 anchor hz ticks stride shutter_samples paced view_count pixel_count
anchor_from_body_tx ty tz qx qy qz qw
body_from_view_tx ty tz qx qy qz qw sx sy
... one transform and projection per view ...
optional_max_turn_degrees_per_second
```

The optional final angular speed limit defaults to zero. A positive value limits head rotation along the shortest arc in virtual time. Translation and the calibrated geometry are preserved. Quaternions are Hamilton XYZW. Each view looks down its local positive Z with Y down. The horizontal and vertical projection scales are the reciprocals of the tangents of the half fields of view. The binary ray table has one little-endian `uint32 view_index, float32 u, float32 v` per output pixel, in client-defined order. UVs cover the rendered view from top left (0, 0) to bottom right (1, 1). A client can concatenate multiple lenses and output shapes in one table.

For animations that snap the character between locations, select `PHAROS_RIG_2` (file) or `PHAROS_RIG_RING_2` (live). Supply two final values, the angular speed limit in degrees per second followed by the linear speed limit in metres per second. Zero disables the corresponding limit. On each tick the mounted body centre moves toward its target by at most the linear limit divided by the tick rate. Each camera and the reported body pose use the same resulting rigid transform. The binary output layout is the same for both protocol versions.

After eight warm-up presents, Pharos writes `capture.bin`. The eight-byte header is `PHARRIG1`. Each tick contains its zero-based uint32 index and seven float32 values for `world_from_body` in translation/XYZW order. When `tick % stride < shutter_samples`, the pose is followed by one float32 relative linear luminance per output pixel. All data is little-endian. A reader can tail the file and wait for complete records. Use `(tick + 0.5) / hz` as the midpoint time of a tick. Set `paced` to 1 to aim for wall-clock real time. A slow readback or writer slows the simulation and preserves the sampling sequence.

During rig capture the D3D11 recorder keeps in-progress dynamic buffer uploads in a CPU shadow. If an upload spans a Present, each sensor view can replay the last committed GPU contents. The game’s Unmap commits the new contents. A physical mapping that prevents replay can still invalidate an exposure.

The session ends with an atomically published `status` containing `ok` or an error. A missing anchor, missing HDR pass, unreplayable image tick or failed write invalidates the capture. A process exit leaves an incomplete session. Keep only sessions with a successful status, the expected sequence and length, and valid external clock telemetry.

## Bounded live transport

A client can select `PHAROS_RIG_RING_1` as the configuration magic. Before publishing the request, it creates and maps `capture.ring` in the session directory. The layout starts with the eight bytes `PHARRNG1`, then four aligned little-endian uint64 fields at offsets 8, 16, 24 and 32. They carry capacity in bytes, total bytes published, total bytes consumed and a reader cancellation flag. Initially both cursors and the flag are zero. The data region starts at byte 64 and occupies exactly the specified capacity (up to 64 MiB). The byte stream has the same header and tick layout as file capture.

One producer and one reader share the mapping. Each cursor is a monotonically increasing byte count. Its offset in the data region is the count modulo capacity. Use interprocess acquire loads and release stores. Pharos publishes only after copying, and the reader advances its cursor only after consuming the bytes. When the ring fills, the game waits for space. The producer rejects a disconnected reader or a full ring with no progress for 30 seconds. A reader sets the cancellation flag before detaching. Successful EOF requires both a drained ring and a successful session status. The client can release the mapping and remove its backing file after capture. Computation and disk use in downstream consumers depend on what they choose to retain.

## Rendering and adding a title

Origins samples the floating-point scene input to its tone mapper, before the display curve and HUD. Pharos bilinearly samples each view and converts linear RGB with weights 0.2126, 0.7152 and 0.0722. The external device implementation supplies pixel-ray geometry, shutter integration, radiometric response and inertial processing. Relative engine light units require calibration for comparison to a physical sensor.

To add a game, register its named animated joint provider with `rig::register_anchor`, map its view/projection and per-instance transforms into the D3D11 replay, and supply the pre-tone-map scene-color input. A provider must return false when the rig is unavailable. The capture request and external rig geometry are independent of these title details. The renderer can draw commands submitted by the game. CPU visibility, level streaming, view-dependent shadows and temporal screen-space effects can limit peripheral coverage.

## Native color capture

Origins also supplies a stationary `world` anchor. The provider returns zero translation and the identity quaternion, so the mount line in `config` sets `world_from_body` directly. The next line still sets the lens relative to the body. This lets the recorder hold both transforms fixed while the gameplay camera turns (source: the `world` provider in `teleport.cpp` and the pose composition in `rig/capture.cpp`).

For example, this configuration takes one native HDR exposure at the fixed upright harbour optical pose from tick 164 of XREAL’s 240 Hz trace, with the recorder's upright 68° horizontal and 87° vertical field of view. As in the Ray-Ban client, the per-view line rolls the native landscape render by +90° and exchanges the projection scales. Rotate the returned raster clockwise once for an upright comparison. Publish it with the usual RGB ring request in an in-world Origins lab running at 240 Hz.

```text
PHAROS_RGB_RING_1 world 240 1 1 1 0 1 0
-688.620789 3568.690918 208.551132 0.19526371 -0.74506662 0.63688548 0.03353661
0 0 0 0 0 0.707106781 0.707106781 1.053780125 1.482560969
0
```

Use `PHAROS_RGB_RING_1` for a single color camera. Use the version 1 configuration with one view and zero output pixels. The camera transform and projection set the rendered view. Omit the ray table. Create the shared ring as above. The byte stream starts with `PHARRGB1`. Every tick carries the same index and body pose as the luminance stream. On image ticks these are followed by two little-endian uint32 dimensions (width, height) and exactly width × height × 8 bytes. Pixels are row-major RGBA binary16, little-endian, without row padding. Origins provides relative linear scene RGB. The device client controls the shutter, optical geometry, response and output encoding. Backpressure can span an image larger than the ring.

## Origins scene visibility experiments

At the Alexandria quay, two stone floor triangles can disappear from the sensor image when the gameplay camera turns. The optical pose and projection stay fixed. In Framework lab `pharos-local-waterfront` r10, a geometry shader recorded the primitives submitted by the stone material before rasterization. It found the triangles at +40° gameplay pitch and neither triangle at level. A second check projects 503 optical rays against those recorded world vertices. Of these rays, 61 intersect one of the two triangles. A hit counts when the rendered axial depth agrees within 10 cm. A nearer object is counted separately.

| Gameplay FOVScale | Measured horizontal FOV at level | Floor hits at level | Floor hits at +40° |
| --- | ---: | ---: | ---: |
| 1.0 (r11) | 72.7° | 0/61 | 61/61 |
| 1.5 (r13) | 99.8° | 61/61 | 61/61 |
| 2.0 (r12) | 121.3° | 61/61 | 0/61 |

At scale 1.5 the same 61 rays also hit the floor at −30° and after returning to level. Across the full 503-ray quay patch, no axial depth changed by more than 20 cm between level and +40° at scale 1.5, compared with 112 rays at both 1.0 and 2.0. At level, increasing the scale from 1.0 to 2.0 increased the nonempty indexed-indirect packets for this stone material in the measured G-buffer selection from 208 to 356. Projecting the measured triangles from the recorded gameplay camera puts them outside its right plane even in that wider view, assuming zero camera roll. The wider FOV changes which geometry reaches replay, possibly through the bounds of a containing object or cluster. Scale 1.5 is a repeatable control for this location.

Static analysis of the Origins 1.62 image places the main CPU visibility volume at view + `0x19b0`. The native producer copies the render camera's volume into it. Both the coarse visual quadtree traversal and partial-node traversal consume the first six planes. Sun-shadow visibility has its own setup. Separately, a GPU trace from Origins r42 shows compute shader `68e7cc98aeb34779` testing scene bounding boxes against hierarchical depth and copying 97 visibility results to CPU-readable staging. The trace identifies a possible later rejection stage. It does not establish which boxes correspond to the floor.

For a paired lab run, put a text file named `visibility` in the **capture session directory** before publishing `rig.request`. Omit it for the control. The mode applies through the eight warm-up presents and capture. It uses the existing rig or native RGB transport. Unknown modes invalidate the request.

| File contents | Experiment |
| --- | --- |
| `cpu` | Expand the six planes of the native main visual pass to enclose the nearby portions of all configured optical views. |
| `hzb` | Report visible for every box already dispatched to the identified scene HZB readback shader. The group count, output indices and copy to staging follow the original dispatch. |
| `cpu+hzb` | Enable both changes in one capture. |

In the CPU experiment, Pharos samples the mounted pose at Present for the next visibility pass. Each lens contributes its origin and four corners at a requested axial depth of 24 m by default. A CPU mode accepts an optional distance in metres from 1 to 128. For example, `cpu 64` requests 64 m along each optical axis. The farthest corner is capped to 8/3 times the requested distance, which reduces the axial extent for especially wide lenses. A 25 cm margin covers small inter-frame movements. The six-plane enclosure also admits some geometry between disjoint views. A proposed plane expansion greater than the corner limit plus 32 m leaves that pass alone. The experiment operates on the main pass's candidate set. Asset streaming, LOD selection, separate occlusion tests, lighting and shadow coverage still depend on native engine decisions. Large head movements between the pose sample and the next scene traversal can exceed the margin.

Use `pharos.log` to check that the requested intervention ran. For `cpu`, the end-of-session counters distinguish the named setup, primary view, fresh plane copy and successful expansion. For `hzb`, look for a nonzero count of scene HZB readback dispatches forced visible. A successful capture status confirms the transport completed. It does not confirm that a particular test ran.

The stock-FOV r15 lab test used one instrumented DLL, one world-space sensor pose and the same rays in every condition. At level, the control and `hzb` each returned 0/61 surveyed floor hits, with both witnesses reaching the wall behind. The `cpu` and `cpu+hzb` settings each returned 61/61. With `cpu` the median absolute floor depth error was 1.76 cm. At +40° the control returned 61/61 and a clear `cpu` repeat returned 61/61. Nearer geometry occluded 40 of the expected floor hits in the first `cpu` exposure at this pitch. All eight primary setup jobs expanded the planes in the level and +40° CPU tests. These results isolate main CPU visibility as a cause of this particular missing mesh.

Across the full 503-ray patch, the clear `cpu` level and +40° depths agreed within 0.63 cm. A clear marker-off repeat at level restored 0/61 hits with all 61 behind the floor. The stock and expanded paths measured 28/27 ms and 30/30 ms median capture intervals respectively in an off/on/on/off sequence (40 two-view image ticks per block, 34 steady intervals measured per block, instrumented depth readback). This measures Framework capture cadence in this scene. It does not predict the cost at native sensor resolution.

At a gameplay heading roughly opposite the sensor, 61 other rays changed from surfaces 35.7–42.0 m away axially to sky. At −30° pitch, 11 sky rays instead hit geometry at 36.9–49.2 m. The nearby floor still passed at both poses. At this fixture's projection scales, the default corner cap limits optical coverage to approximately 23 m axial. The selectable longer range allows a separate A/B on those distant surfaces.

Residency is a separate variable in a far-harbour test. Static analysis of `Graphic::LODSelectorStreamingManager` found an axis-aligned positional query, with an optional additional entity position and radius on two of six update phases. A turn in place leaves that interest position unchanged. In earlier teleport tests, collision took roughly a second and textures and LODs several seconds to settle. Let the location settle before both comparison runs, keep the optical pose fixed, and measure geometry depth as well as RGB. The eight capture warm-up presents only prime replay.
