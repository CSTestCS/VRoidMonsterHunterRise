# VRoid Avatar for Monster Hunter Rise (PC / Steam)

Replaces your hunter with **any VRoid / VRM avatar you provide**. The avatar plays the hunter's
animations, keeps its own body proportions and is scaled to the hunter's height.

**Players: download [`dist/VRoidAvatar_MHRise.zip`](dist/VRoidAvatar_MHRise.zip) and read the
`README.txt` inside.** There is no conversion step, no .bat file and no command prompt:

1. Install [REFramework](https://www.nexusmods.com/monsterhunterrise/mods/26) (needed by most MH Rise mods).
2. Install `VRoidAvatar_MHRise.zip` with Fluffy Mod Manager, or extract it into the game folder
   (the folder with `MonsterHunterRise.exe`).
3. Put your `.vrm` file (VRoid Studio: *Export → Export as VRM*) into
   `reframework\data\VRoidAvatar\avatars\`.
4. Start the game. Press **Insert** for the REFramework menu → *Script Generated UI* → *VRoid Avatar*
   to pick an avatar and adjust it. **F7** toggles the avatar on and off.

## How it works

The mod is a native REFramework plugin (`reframework/plugins/VRoidAvatar.dll`) plus a small Lua menu.

* **Loading**: parses the `.vrm` (VRM 0.x and 1.0, glTF binary) at runtime: meshes, skins,
  humanoid bone map, MToon / unlit materials and textures.
* **Retargeting**: every frame it reads the hunter's joint rotations (`via.Joint`) and maps the
  hunter skeleton onto the VRM humanoid bones by name. MH Rise's own joint names are built in
  (`Waist_00`, `Spine_00`/`01`, `Neck_00`, `Head_00`, `L_Arm_00`..`03` = shoulder, upper arm, forearm,
  hand, `L_Leg_00`..`03` = thigh, shin, foot, toes, `L_Finger_00`..`15`; `R_` for the right side; taken from
  the MH Rise reference skeleton in [Modding-Toolkit](https://github.com/NLboom0258/Modding-Toolkit)).
  Other skeletons fall back to keyword and body-shape matching. Bone rotations are transferred as
  world-space deltas relative to each skeleton's rest pose, after first matching the avatar's
  T-pose to the hunter's A-pose. The avatar's own bone lengths are kept. The scale is
  hunter height / avatar height and follows the in-game height slider.
* **Drawing**: the avatar is drawn by its own Direct3D 12 renderer onto the game's frame, using
  the game camera. The game's scene depth buffer is sampled so terrain, monsters and other
  objects in front of the avatar hide it. The hunter's own body meshes are hidden; weapon, Kinsect
  and similar meshes stay visible.
* **Lighting**: the plugin reads the game's strongest `via.render.DirectionalLight` (direction, color,
  color temperature) for the key light. Each frame the renderer also copies the game's finished image
  before drawing the avatar, shrinks it to a 64-pixel-wide light map, and lights the avatar from the
  area around it on screen. This follows the game's exposure, time of day, weather, shade and local
  light such as fire.
* **Materials**: each avatar material gets a surface preset (`src/core/materials.cpp`: toon, skin,
  cloth, thin cloth, leather, metal, hair, glossy, fur, glass, unlit), guessed from its name and changeable
  per avatar in the menu. The presets add highlights, sheen and light wrap blended with the VRoid toon look;
  glass is drawn see-through with Fresnel reflections.
* **UI**: MH Rise keeps no picture without its HUD. `src/plugin/ui_capture.cpp` hooks
  `ID3D12CommandQueue::ExecuteCommandLists` (plus `ResourceBarrier` and `Reset` of the command lists, to know
  which lists touch a swap chain buffer). The gaps between the game's command lists are numbered back from the end
  of the frame, because recording order says nothing about the order the GPU runs them in. The mod can split the
  game's `ExecuteCommandLists` call at a gap and run its own work there: either draw the avatar just before the
  HUD's list (way 1), or copy the game's separate UI layer and blend the avatar under it at present (way 2, keeps
  see-through panels). A search (one copy per frame) measures each gap against the finished frame and picks the
  way and gap; regular checks re-search if it stops matching. With the option off the hooks pass straight
  through and nothing is copied or measured.
* **Weapon models**: `.fbx` files in `reframework/data/VRoidAvatar/weapons` (binary or ASCII FBX 7.x,
  `src/core/fbx.cpp`) are loaded with their materials and textures and uploaded with the avatar as two copies on
  two extra skinning matrices. Each frame the game's weapon objects (`DB_R085`, `DB_L085`, ...) give the rotation;
  the position keeps the weapon's offset from the nearest hunter joint, measured from the matching avatar bone. The menu
  turns them about the model's own axes (a stored quaternion); the hunter's weapon can be shown alongside.
* **Frame pairing**: the game thread can hand over the next frame's data while the current picture is presented.
  The same hooks note which frame data was newest when the game started recording each frame, and the renderer
  draws that one, so the avatar stays locked to the weapon and the world while the camera turns.
* **Close objects**: surfaces 2 cm or more in front of the avatar hide it (the weapon on the hunter's back). A probe
  checks that the hidden hunter is not in the game's depth buffer; if it is, a 15 cm margin is used instead.
* **Physics**: VRM spring bones (VRM 0.x `secondaryAnimation` and VRM 1.0 `VRMC_springBone`) are
  simulated with the avatar's own sphere and capsule colliders, in world space. A setting controls
  how much the hunter's travel through the world swings them.
* **Menu**: `reframework/autorun/VRoidAvatar_UI.lua` reads and writes
  `reframework/data/VRoidAvatar/settings.json`. The plugin reports its state in `status.json`.

Limitations: DirectX 12 mode only, no facial expressions, no shadows cast onto the avatar, springs
collide only with the avatar's own body, and only the local player is replaced.

## Test render

![Test render](docs/render_test.png)

Output of `tests/render_test.cpp`: the plugin's renderer drawing pixiv's three-vrm-girl sample VRM retargeted onto a
synthetic RE Engine skeleton (left), and the same frame with a fake game depth buffer hiding the
lower-left quarter of the screen (right).

![Game lighting test](docs/game_lighting_test.png)

Game lighting: the same two sample avatars drawn over a bright daytime frame and a dark night frame.
The light is taken from the frame itself, plus a warm or cool sun colour.

## Building

Cross-compiled on Linux with MinGW-w64 (`apt install mingw-w64 g++ zip`):

```
./build.sh                      # builds the DLL, the tests and dist/VRoidAvatar_MHRise.zip
TEST_VRM=model.vrm ./build.sh   # also runs the core retargeting test on a VRM
```

Tests:

* `tests/core_test.cpp` (host): VRM loading, automatic bone mapping, rest-pose matching, height
  scaling, facing and left/right checks, posed limb directions and bone-length preservation,
  using a synthetic RE Engine style skeleton. Spring bones: stability, collider penetration,
  inertia while running, and the rest pose with physics off.
* `tests/render_test.cpp` (Windows/Wine): renders a VRM with the plugin's D3D12 renderer to PNG,
  with and without a fake scene depth buffer, and with game lighting over a day and a night frame.
* `tests/plugin_smoke.cpp` (Windows/Wine): loads the DLL with a fake REFramework host and checks
  initialization, the settings and status files, and background avatar loading.

## Source layout

| Path | Contents |
| --- | --- |
| `src/core/` | Platform-independent: math, VRM loader, skeleton auto-mapping, retargeting, surface presets |
| `src/plugin/` | REFramework plugin: game access (`game.cpp`), SDK wrappers (`re_api.cpp`), D3D12 renderer, entry point |
| `mod/` | Files shipped in the zip (Lua UI, README.txt, modinfo.ini for Fluffy) |
| `third_party/` | REFramework API headers (MIT), nlohmann/json, stb_image |
