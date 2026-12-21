VRoid Avatar for Monster Hunter Rise (Steam)
=============================================

Plays as your own VRoid / VRM avatar instead of the hunter. The avatar copies the hunter's
animations in real time, keeps its own body proportions and is automatically resized to your
hunter's height. Your weapon, Palamute and Palico stay as they are.

The avatar is lit by the game: it takes the colour of the game's sun and the brightness and
colour of its surroundings (day, night, shade, caves, fire and lava glow). Hair, skirts and
accessories move with the physics (spring bones) that VRoid Studio puts into the avatar.

Nothing to convert, no command prompt: drop your .vrm file in a folder and play.


REQUIREMENTS
------------
1. Monster Hunter Rise on Steam (with or without Sunbreak), running in DirectX 12 mode
   (the default; check Options > Display > Graphics Settings > "DirectX 12").
2. REFramework for Monster Hunter Rise
   https://www.nexusmods.com/monsterhunterrise/mods/26
   or the newest build at https://github.com/praydog/REFramework-nightly/releases (MHRISE.zip)
   Installing it = putting its dinput8.dll into the game folder.


INSTALL
-------
Option A - Fluffy Mod Manager:
   Drag VRoidAvatar_MHRise.zip into Fluffy Mod Manager's window and enable "VRoid Avatar".

Option B - by hand:
   Open the zip and copy the "reframework" folder into your game folder
   (Steam > Monster Hunter Rise > Manage > Browse local files). Allow it to merge with the
   existing reframework folder.

Then put your avatar:
   Copy your .vrm file (exported from VRoid Studio, VRM 0.x or VRM 1.0) into
      <game folder>\reframework\data\VRoidAvatar\avatars\

Start the game. Once you are in the village or on a quest your hunter is replaced by the avatar.


IN-GAME
-------
F7           show / hide the avatar (hunter comes back when hidden)
Insert       opens the REFramework menu -> "Script Generated UI" -> "VRoid Avatar":
             pick between several avatars, change size, lighting, physics, etc.

MATERIALS (menu "Materials")
  Every part of the avatar gets a surface type, guessed from its material name (VRoid names
  end in _SKIN, _HAIR, _CLOTH ...). Change any of them; the choice is saved for that avatar file.
    VRoid toon   the avatar's own anime look (faces, eyes)
    Skin         soft light that glows through thin edges
    Cloth        matte fabric
    Thin cloth   shirts, stockings; light shines through
    Leather      boots, belts, gloves
    Metal        armour, buckles, jewellery; coloured reflections
    Hair         highlights
    Glossy       plastic, latex, lacquer
    Fur / wool   very soft
    Glass        see-through with bright reflections (visors, lenses, clear plastic)
    Unlit        no lighting (glowing parts)
  Glass only shows what is under it if the avatar has a body under its clothes
  (VRoid Studio's "delete hidden body" export option removes it).


TROUBLESHOOTING
---------------
The first line of the REFramework menu "VRoid Avatar" section says what the mod is doing or
waiting for ("OK: Active ..." when everything works). If the hunter is not replaced, that line
tells you which step is stuck. Please include it (or status.json) when reporting a problem.
Also useful:
  reframework\data\VRoidAvatar\status.json          what the mod is doing
  reframework\data\VRoidAvatar\hunter_skeleton.txt  the hunter's bones and how they were matched
  re2_framework_log.txt (game folder)               REFramework's log; lines start with [VRoidAvatar]

* "Avatar on screen" (in the menu) shows how many pixels the avatar covers and whether the game's
  depth buffer is used to hide it behind scenery. The mod measures this itself and switches the
  scenery check off when the game's depth buffer would hide the whole avatar. 0 pixels means the
  avatar is drawn somewhere off screen: please send status.json.
* Stutter / lag spikes -> status.json "slowest_steps" lists the mod's slowest steps of the last
  ~10 seconds (anything over 2 ms). Please send it along with the problem.
* "Plugin: NOT LOADED"      -> VRoidAvatar.dll must be in <game>\reframework\plugins\ and REFramework installed.
* Avatar not visible, hunter still visible -> check the status for an error; make sure the game is in DX12 mode.
* Avatar looks inside-out   -> Troubleshooting > "Flip triangle winding".
* Avatar is hidden by everything / never hidden by walls -> toggle "Hidden behind scenery".
* HUD / name tags drawn behind the avatar -> "Game UI in front of the avatar" (Display) must be on;
  the menu line "UI in front" says whether it works. With HDR output it is not available.
  The game keeps no picture without its HUD, so the mod copies the screen itself while the game
  draws it, and picks the copy taken just before the HUD (it tries each of the game's drawing
  passes in turn). The first few seconds after loading it searches ("searching for the picture
  before the HUD"); it reads "on, screen copy before the HUD" when it works. It needs the HUD
  on screen to find it, and the avatar is always drawn while it searches. Copies that still hold
  an earlier frame (they would hide the avatar, or make it blink when the Palico or anything
  moves near it) are recognised and never used. If it says anything else, please send
  status.json ("ui_layering" says what the mod saw).
* Black screen after loading into a quest -> since v1.3.1 the mod waits until the game's picture
  is back (menu line "Game picture"); the hunter is shown and the avatar not drawn until then.
* Tight clothes flickering against the skin -> fixed in v1.3.1 (the avatar is drawn relative to
  the camera, and the scenery check compares real distances). If parts still vanish near walls,
  try "Hidden behind scenery" off to see whether the scenery check is the cause.
* Weapon hidden together with the hunter -> Hunter > "Show the hunter's weapon".
* Weapon on the back drawn behind the avatar, or sliding in and out of it when the camera turns
  -> fixed in v1.4.4. The avatar is drawn with the frame data of the picture the game is showing
  (status.json "frame_pairing"), and objects just in front of the avatar now hide it (menu line
  "Avatar on screen" says "close objects ... drawn in front of the avatar").
* Avatar the wrong size or floating after loading into a quest -> make sure Size is 1.0 and
  Height offset 0; the avatar follows the game's camera automatically since v1.3.0.
* Avatar lags behind the camera by a frame -> Troubleshooting > "Frame delay" (0 = automatic;
  each step draws one frame older on top of that).
* A limb bends the wrong way -> open hunter_skeleton.txt and correct the bone in bone_map.json
  (same folder), e.g.  { "leftLowerArm": "L_Arm_02" }, then press "Reload avatar".
  MH Rise names: Waist_00 (hips), Spine_00/01, Neck_00, Head_00, L_Arm_00 (shoulder),
  L_Arm_01 (upper arm), L_Arm_02 (forearm), L_Arm_03 (hand), L_Leg_00 (thigh), L_Leg_01 (shin),
  L_Leg_02 (foot), L_Leg_03 (toes), L_Finger_00..15; R_ for the right side.
* Feet float or sink        -> Size & position > Height offset.
* Avatar too bright / dark  -> Lighting > Exposure. "Use the game's lighting" off = fixed toon lighting.
* Hair swings too much when running or wirebugging -> Physics > Inertia (lower).
  Hair sticks out or is too floppy -> Physics > Gravity / Stiffness.

Limitations: facial expressions are not animated. The game's lighting is matched from the
picture the game draws, so the avatar does not receive sharp shadows cast onto it (e.g. a branch
shadow on its face), and very bright HUD elements right next to it can tint it slightly.
Physics collides only with the avatar's own body, not with the ground or monsters.
Only your own hunter is replaced, other players see the normal hunter.

To uninstall: disable it in Fluffy Mod Manager or delete
  reframework\plugins\VRoidAvatar.dll and reframework\autorun\VRoidAvatar_UI.lua
