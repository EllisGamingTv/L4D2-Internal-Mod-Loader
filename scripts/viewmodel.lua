-- @name Advanced Viewmodel
-- @author IML example
-- @api 1
-- @perm patch
--
-- The same change the reference cheat makes, and it is convars, not a hook:
--
--   cl_viewmodelfovsurvivor   the viewmodel's own field of view
--   viewmodel_x / _y / _z     where the weapon sits on screen
--   fov_desired               the player's own field of view
--
-- Each convar is written and then read back. If its own setter does not take
-- the value - which is what the viewmodel offsets do - the loader writes the
-- float straight into the convar. viewmodel.set returns a table that says what
-- applied, so a partial result is visible instead of an error.
--
-- Values from the reference: viewmodel FOV 78, offset 10 / 10 / -7.

features.enable("viewmodel")
-- put ur custom value here
local applied = viewmodel.set(78, 10, 10, -7)

log(string.format("viewmodel: fov %s, x %s, y %s, z %s",
    tostring(applied.fov), tostring(applied.x), tostring(applied.y), tostring(applied.z)))

view.set_player_fov(90)

hooks.on_unload(function()
    viewmodel.reset()
    view.set_player_fov(0)      -- 0 = put fov_desired back
    features.disable("viewmodel")
    log("viewmodel: back to the game's own settings")
end)
