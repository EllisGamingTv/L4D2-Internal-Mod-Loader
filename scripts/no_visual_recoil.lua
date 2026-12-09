-- @name No Visual Recoil
-- @author IML example
-- @api 1
-- @perm patch
--
-- The camera shake you see when you fire. The game builds the rendered view
-- from your eye angles plus the player's punch angle; this feature clears the
-- punch for that one call and puts it straight back, so the view stops shaking
-- and the real punch - which is what the shot uses - is not touched.
--
-- Loader-owned: the detour is in the loader, and this script only asks for it
-- by name. Off again when the script is unloaded.

if features.enable("no_visual_recoil") then
    log("no visual recoil: on")
else
    log("no visual recoil: failed - see the line above")
end

hooks.on_unload(function()
    features.disable("no_visual_recoil")
    log("no visual recoil: off again")
end)
