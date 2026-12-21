-- VRoid Avatar for Monster Hunter Rise: in-game settings (REFramework menu, press Insert).
-- The rendering itself is done by reframework/plugins/VRoidAvatar.dll; this script only edits
-- reframework/data/VRoidAvatar/settings.json and shows the plugin's status.

local SETTINGS = "VRoidAvatar\\settings.json"
local STATUS = "VRoidAvatar\\status.json"

local settings = json.load_file(SETTINGS) or {}
local status = json.load_file(STATUS) or {}
local last_rev = status.settings_rev or 0
local frame = 0

local defaults = {
    enabled = true, avatar = "", scale = 1.0, height_offset = 0.0, brightness = 1.0, ambient = 0.25,
    shade_strength = 1.0, occlusion = true, hide_hunter = true, hide_hunter_shadow = false, fingers = true,
    show_weapons = true, ui_over_avatar = true, weapon_model = "",
    match_rest_pose = true, flip_winding = false, latency_frames = 0, depth_bias = 0.0005, reload = 0,
    toggle_key = "F7",
    game_lighting = true, light_exposure = 1.0, light_saturation = 0.35,
    physics = true, physics_inertia = 0.5, physics_gravity = 1.0, physics_stiffness = 1.0,
}
for k, v in pairs(defaults) do
    if settings[k] == nil then settings[k] = v end
end

local function save()
    json.dump_file(SETTINGS, settings)
end

local function refresh_status()
    local s = json.load_file(STATUS)
    if s ~= nil then
        status = s
        -- the plugin changed settings itself (e.g. the toggle hotkey): reload them
        if (status.settings_rev or 0) ~= last_rev then
            last_rev = status.settings_rev or 0
            local fresh = json.load_file(SETTINGS)
            if fresh ~= nil then
                for k, v in pairs(fresh) do settings[k] = v end
            end
        end
    end
end

re.on_frame(function()
    frame = frame + 1
    if frame % 60 == 0 then refresh_status() end
end)

local function checkbox(label, key, tooltip)
    local changed, v = imgui.checkbox(label, settings[key])
    if changed then settings[key] = v; save() end
    if tooltip and imgui.is_item_hovered() then imgui.set_tooltip(tooltip) end
end

local function slider(label, key, min, max, tooltip)
    local changed, v = imgui.slider_float(label, settings[key], min, max)
    if changed then settings[key] = v; save() end
    if tooltip and imgui.is_item_hovered() then imgui.set_tooltip(tooltip) end
end

-- one surface preset per material of a model, saved for that model's file (avatar .vrm or weapon .fbx)
local function material_editor(file, mats, what, id)
    local presets = status.surface_presets or {}
    local names = {}
    for i, p in ipairs(presets) do names[i] = p.name end
    if type(settings.materials) ~= "table" then settings.materials = {} end
    local mine = settings.materials[file]
    if type(mine) ~= "table" then mine = {} end
    if #mats == 0 or #names == 0 then
        imgui.text("(load " .. (what == "avatar" and "an avatar" or "a weapon model") .. " to edit its materials)")
        return
    end
    imgui.text("Surface of each part (saved for " .. file .. "):")
    for i, m in ipairs(mats) do
        local label = tostring(m.name):gsub(" %(Instance%)", ""):gsub("^N%d+_%d+_%d*_?", "")
        local chosen = mine[m.name] or m.auto
        local idx = 1
        for j, n in ipairs(names) do if n == chosen then idx = j end end
        local changed, v = imgui.combo(label .. "##" .. id .. i, idx, names)
        if changed then
            mine[m.name] = names[v]
            settings.materials[file] = mine
            save()
        end
        if imgui.is_item_hovered() then
            local d = presets[idx] and presets[idx].description or ""
            imgui.set_tooltip(tostring(m.name) .. "\n" .. d .. "\n(automatic choice: " .. tostring(m.auto) .. ")")
        end
    end
    if imgui.button("Reset this " .. what .. "'s materials to automatic##" .. id) then
        settings.materials[file] = nil
        save()
    end
end

-- position / rotation / size of the chosen weapon model, saved per weapon file. The offhand copy (dual blades,
-- shield...) has its own position and rotation ("l" keys); until one is set it uses the main hand's value.
local function weapon_adjust_editor(file)
    if type(settings.weapon_adjust) ~= "table" then settings.weapon_adjust = {} end
    local a = settings.weapon_adjust[file]
    if type(a) ~= "table" then a = {} end
    local function num(label, key, min, max, default, tooltip)
        local changed, v = imgui.slider_float(label, a[key] or default, min, max)
        if changed then
            a[key] = v
            settings.weapon_adjust[file] = a
            save()
        end
        if tooltip and imgui.is_item_hovered() then imgui.set_tooltip(tooltip) end
    end
    local function hand(prefix, id, main)
        local function d(k) return main and 0.0 or (a[k] or 0.0) end
        num("Move X (cm)##" .. id, prefix .. "x", -50.0, 50.0, d("x"), "Along the weapon's own axes, from the handle")
        num("Move Y (cm)##" .. id, prefix .. "y", -50.0, 50.0, d("y"))
        num("Move Z (cm)##" .. id, prefix .. "z", -50.0, 50.0, d("z"))
        num("Turn X (degrees)##" .. id, prefix .. "rx", -180.0, 180.0, d("rx"), "If the blade points the wrong way, try 90 / -90 / 180 on one axis")
        num("Turn Y (degrees)##" .. id, prefix .. "ry", -180.0, 180.0, d("ry"))
        num("Turn Z (degrees)##" .. id, prefix .. "rz", -180.0, 180.0, d("rz"))
    end
    num("Size##wadj", "scale", 0.1, 5.0, 1.0, "1.0 = the size in the .fbx file (both hands)")
    if imgui.tree_node("Main hand (right)") then
        hand("", "wmain", true)
        imgui.tree_pop()
    end
    if imgui.tree_node("Offhand (left: second dual blade, shield...)") then
        imgui.text("Until changed here, each value follows the main hand.")
        hand("l", "woff", false)
        if imgui.button("Offhand: follow the main hand again##woff") then
            for _, k in ipairs({ "lx", "ly", "lz", "lrx", "lry", "lrz" }) do a[k] = nil end
            settings.weapon_adjust[file] = a
            save()
        end
        imgui.tree_pop()
    end
    if imgui.button("Reset position, rotation and size##wadj") then
        settings.weapon_adjust[file] = nil
        save()
    end
end

re.on_draw_ui(function()
    if not imgui.tree_node("VRoid Avatar") then return end

    -- what the mod is doing right now
    if not status.version then
        imgui.text_colored("Plugin NOT LOADED: VRoidAvatar.dll must be in <game>\\reframework\\plugins", 0xFF4040FF)
    elseif status.stage then
        local active = string.sub(status.stage, 1, 6) == "Active"
        imgui.text_colored((active and "OK: " or "Status: ") .. status.stage, active and 0xFF40FF40 or 0xFF40C0FF)
    end

    checkbox("Show avatar (" .. tostring(settings.toggle_key) .. ")", "enabled", "Toggle in-game with the " .. tostring(settings.toggle_key) .. " key")

    -- avatar picker
    local list = status.avatars or {}
    if #list == 0 then
        imgui.text_colored("No avatars found!", 0xFF4040FF)
        imgui.text("Put your .vrm files into:")
        imgui.text("  <game folder>\\reframework\\data\\VRoidAvatar\\avatars")
    else
        local current = 1
        for i, name in ipairs(list) do
            if name == settings.avatar then current = i end
        end
        local changed, idx = imgui.combo("Avatar", current, list)
        if changed then settings.avatar = list[idx]; save() end
    end
    if imgui.button("Reload avatar / re-scan folder") then
        settings.reload = (settings.reload or 0) + 1
        save()
    end

    imgui.spacing()
    if imgui.tree_node("Size & position") then
        slider("Size multiplier", "scale", 0.5, 1.5, "1.0 = same height as your hunter")
        slider("Height offset (m)", "height_offset", -0.3, 0.3, "Raise or lower the avatar if its feet float or sink")
        imgui.tree_pop()
    end

    if imgui.tree_node("Lighting") then
        checkbox("Use the game's lighting", "game_lighting",
            "Light the avatar with the game's sun color and the light around it (time of day, shade, caves, fire).\nOff: fixed toon lighting.")
        if settings.game_lighting then
            slider("Exposure", "light_exposure", 0.3, 2.5, "Overall brightness of the light taken from the game")
            slider("Light color", "light_saturation", 0.0, 1.0, "How much the surroundings' colors tint the avatar")
        end
        slider("Direct light", "brightness", 0.2, 2.0)
        slider("Ambient light", "ambient", 0.0, 1.0)
        slider("Toon shadow strength", "shade_strength", 0.0, 1.0)
        checkbox("Hidden behind scenery", "occlusion", "Uses the game's depth buffer so walls and monsters can cover the avatar")
        checkbox("Game UI in front of the avatar", "ui_over_avatar", "Keeps the HUD, name tags and menus drawn over the avatar")
        imgui.tree_pop()
    end

    if imgui.tree_node("Materials") then
        material_editor(status.avatar_file or "", status.materials or {}, "avatar", "mat")
        imgui.tree_pop()
    end

    if imgui.tree_node("Physics (hair, skirt, accessories)") then
        checkbox("Enable physics", "physics", "Uses the spring bones set up in the VRM (VRoid Studio sets these up for hair and clothes)")
        if settings.physics then
            slider("Inertia", "physics_inertia", 0.0, 1.0, "How much running, jumping and wirebug moves swing hair and clothes")
            slider("Gravity", "physics_gravity", 0.0, 3.0, "Multiplies the avatar's own gravity settings")
            slider("Stiffness", "physics_stiffness", 0.2, 3.0, "Higher = springs return to shape faster")
        end
        imgui.tree_pop()
    end

    if imgui.tree_node("Hunter") then
        checkbox("Hide the hunter's own model", "hide_hunter")
        checkbox("Also hide the hunter's shadow", "hide_hunter_shadow", "By default the hunter's shadow stays so the avatar has a shadow")
        checkbox("Show the hunter's weapon", "show_weapons", "Keeps the weapon (and other parts not worn on the body) visible so the avatar holds it")
        local meshes = status.hunter_meshes or {}
        if #meshes > 0 and imgui.tree_node("Hunter parts (" .. #meshes .. ")") then
            for _, m in ipairs(meshes) do
                imgui.text((m.hidden and "[hidden]  " or "[visible] ") .. tostring(m.name))
            end
            imgui.tree_pop()
        end
        imgui.tree_pop()
    end

    if imgui.tree_node("Weapon models") then
        local wlist = status.weapons or {}
        local items = { "(none: no weapon model)" }
        for i, name in ipairs(wlist) do items[i + 1] = name end
        local current = 1
        for i, name in ipairs(wlist) do
            if name == settings.weapon_model then current = i + 1 end
        end
        local changed, idx = imgui.combo("Weapon model", current, items)
        if changed then
            settings.weapon_model = idx == 1 and "" or items[idx]
            save()
        end
        if imgui.is_item_hovered() then
            imgui.set_tooltip("Shown instead of the hunter's weapon when \"Show the hunter's weapon\" (Hunter section) is off.\nWith two weapons (dual blades, shield...) it is shown in both hands.")
        end
        if #wlist == 0 then
            imgui.text("Put .fbx files (origin = handle) into:")
            imgui.text("  <game folder>\\reframework\\data\\VRoidAvatar\\weapons")
            imgui.text("then press \"Reload avatar / re-scan folder\".")
        end
        if settings.show_weapons and (settings.weapon_model or "") ~= "" then
            imgui.text_colored("Untick \"Show the hunter's weapon\" (Hunter section) to use the weapon model.", 0xFF40C0FF)
        end
        if status.weapon_loading then imgui.text("Loading the weapon model...") end
        if status.weapon_error and status.weapon_error ~= "" then
            imgui.text_colored("Weapon model problem: " .. status.weapon_error, 0xFF4040FF)
        end
        local wfile = status.weapon_file or ""
        if wfile ~= "" then
            if status.weapon_size and status.weapon_size ~= "" then imgui.text(wfile .. ": " .. status.weapon_size) end
            for _, n in ipairs(status.weapon_notes or {}) do imgui.text("  " .. tostring(n)) end
            if status.weapon_parts and status.weapon_parts ~= "" then imgui.text("Game weapon: " .. status.weapon_parts) end
            if imgui.tree_node("Position, rotation and size") then
                weapon_adjust_editor(wfile)
                imgui.tree_pop()
            end
            if imgui.tree_node("Weapon materials") then
                material_editor(wfile, status.weapon_materials or {}, "weapon", "wmat")
                imgui.tree_pop()
            end
        end
        imgui.tree_pop()
    end

    if imgui.tree_node("Troubleshooting") then
        checkbox("Animate fingers", "fingers")
        checkbox("Match rest pose (A-pose/T-pose)", "match_rest_pose")
        checkbox("Flip triangle winding", "flip_winding", "Turn on if the avatar looks inside-out")
        local changed, v = imgui.slider_int("Frame delay", settings.latency_frames, 0, 3)
        if changed then settings.latency_frames = v; save() end
        if imgui.is_item_hovered() then imgui.set_tooltip("0 = automatic (the mod matches its frames to the game's). Increase only if the avatar runs ahead of the camera") end
        local c2, b = imgui.drag_float("Depth bias", settings.depth_bias, 0.0001, 0.0, 0.05)
        if c2 then settings.depth_bias = b; save() end
        imgui.tree_pop()
    end

    -- status
    imgui.spacing()
    imgui.text("Status")
    imgui.text("  Plugin: " .. (status.version and ("v" .. status.version) or "NOT LOADED (is VRoidAvatar.dll in reframework\\plugins?)"))
    if status.avatar_title and status.avatar_title ~= "" then
        imgui.text("  Avatar: " .. status.avatar_title .. (status.avatar_author ~= "" and (" by " .. status.avatar_author) or ""))
    end
    if status.loading then imgui.text("  Loading avatar...") end
    if status.load_error and status.load_error ~= "" then imgui.text_colored("  " .. status.load_error, 0xFF4040FF) end
    if status.gpu_error and status.gpu_error ~= "" then imgui.text_colored("  " .. status.gpu_error, 0xFF4040FF) end
    imgui.text("  Hunter: " .. (status.hunter_found and (tostring(status.hunter_joints) .. " bones") or "not found"))
    if status.hunter_search then imgui.text("  Hunter search: " .. tostring(status.hunter_search)) end
    if status.avatar_check and status.avatar_check ~= "" then imgui.text("  Avatar on screen: " .. tostring(status.avatar_check)) end
    if status.ui_layering and status.ui_layering ~= "" then imgui.text("  UI in front: " .. tostring(status.ui_layering)) end
    if status.game_picture and status.game_picture ~= "" then imgui.text("  Game picture: " .. tostring(status.game_picture)) end
    if status.bone_matching and status.bone_matching ~= "" then imgui.text("  Bones matched by: " .. tostring(status.bone_matching)) end
    if status.hidden_meshes then
        imgui.text("  Hunter parts hidden: " .. tostring(status.hidden_meshes) ..
            ((status.hide_method and status.hide_method ~= "") and (" (" .. status.hide_method .. ")") or ""))
    end
    if status.retarget_error and status.retarget_error ~= "" then imgui.text_colored("  " .. status.retarget_error, 0xFF4040FF) end
    if status.retarget_ok then imgui.text(string.format("  Scale: %.3f", status.scale or 0)) end
    imgui.text("  Renderer: " .. tostring(status.renderer or "?"))
    imgui.text("  Scenery depth: " .. tostring(status.depth or "?"))
    if settings.game_lighting and status.sun then
        imgui.text("  Game sun: " .. (status.sun.found and (tostring(status.sun.name) .. " (" .. tostring(status.sun.lights) .. " lights)") or "not found, using a default direction"))
    end
    if status.spring_bones then imgui.text("  Physics bones: " .. tostring(status.spring_bones)) end
    for _, n in ipairs(status.notes or {}) do imgui.text("  Note: " .. n) end
    if status.mapping and imgui.tree_node("Bone mapping") then
        for k, v in pairs(status.mapping) do imgui.text(k .. " = " .. v) end
        imgui.tree_pop()
    end

    imgui.tree_pop()
end)
