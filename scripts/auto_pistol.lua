-- @name Auto Pistol
-- @author IML example
-- @api 1
-- @perm command
--
-- A semi-automatic weapon refuses to fire again while the attack bit stays
-- held. This releases the bit on alternating commands, so the weapon sees a
-- fresh press instead of one held press, and its refire gate opens again.
--
-- The whole trick is two lines, and it needs no weapon lookup at all: it
-- applies to every weapon. A full-auto weapon is gated by its own refire
-- cooldown, which is many ticks long, so one released tick does not slow it.

local pressed = false

hooks.on_command(function(cmd)
    if pressed and (cmd.buttons & 1) ~= 0 then
        cmd.buttons = cmd.buttons - 1     -- clear IN_ATTACK
    end

    pressed = (cmd.buttons & 1) ~= 0
end)
