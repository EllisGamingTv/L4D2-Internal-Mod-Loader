-- @name Enable Mods Online
-- @author IML example
-- @api 1
-- @perm patch
--
-- The same change the "enable mods online" PowerShell script makes: one byte
-- at engine.dll+350575, the addon-online flag, set to 0x5E.
--
-- The loader owns that byte. This script only asks for the patch by name, so
-- the sandbox keeps its rule: a script can name a change, never an address.
-- The original byte is saved when the patch goes on and put back when the
-- script is unloaded.
--
-- Local play and private servers only. An official VAC server does not allow
-- this, and this patch does not change that.

local applied = patches.enable("online_mods")

log("online mods: " .. (applied and "on" or "failed - see the Console"))

hooks.on_unload(function()
    patches.disable("online_mods")
    log("online mods: off again")
end)
