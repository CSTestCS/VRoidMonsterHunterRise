VRoid Avatar for Monster Hunter Rise (Steam)
=============================================

Plays as your own VRoid / VRM avatar instead of the hunter. The avatar copies the hunter's
animations in real time, keeps its own body proportions and is automatically resized to your
hunter's height. Your weapon, Palamute and Palico stay as they are.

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
             pick between several avatars, change size, brightness, etc.


TROUBLESHOOTING
---------------
The REFramework menu "VRoid Avatar" section shows a status report. Also useful:
  reframework\data\VRoidAvatar\status.json          what the mod is doing
  reframework\data\VRoidAvatar\hunter_skeleton.txt  the hunter's bones and how they were matched
  re2_framework_log.txt (game folder)               REFramework's log; lines start with [VRoidAvatar]

* "Plugin: NOT LOADED"      -> VRoidAvatar.dll must be in <game>\reframework\plugins\ and REFramework installed.
* Avatar not visible, hunter still visible -> check the status for an error; make sure the game is in DX12 mode.
* Avatar looks inside-out   -> Troubleshooting > "Flip triangle winding".
* Avatar is hidden by everything / never hidden by walls -> toggle "Hidden behind scenery".
* Avatar lags behind the camera by a frame -> Troubleshooting > "Frame delay".
* A limb bends the wrong way -> open hunter_skeleton.txt and correct the bone in bone_map.json
  (same folder), e.g.  { "leftLowerArm": "L_Forearm" }, then press "Reload avatar".
* Feet float or sink        -> Size & position > Height offset.

Limitations: hair/skirt physics (VRM spring bones) and facial expressions are not simulated;
the avatar uses its own toon shading, so it does not pick up the game's lights or shadows.
Only your own hunter is replaced, other players see the normal hunter.

To uninstall: disable it in Fluffy Mod Manager or delete
  reframework\plugins\VRoidAvatar.dll and reframework\autorun\VRoidAvatar_UI.lua
