-- Bot link for PCSX-Redux: lets port/tools/bot.py play the original game.
--
-- Same lockstep protocol as the PC port (--bot-state / --bot-input): after
-- every displayed frame, one line of JSON game state goes to the state pipe
-- and one line comes back with the buttons to hold (PsyQ PadRead bits, as
-- PC_BTN_*). The state has the keys of port/game/bot_state.c, read from
-- emulated RAM with the offsets of `vagrantstory --emu-layout` and the
-- addresses of the PS1 build's ELFs; bot.py writes them into BRIDGE (a Lua
-- file loaded first). A frame is a VSync call that waits (mode 0 or > 1),
-- as in the port (timing.c); that needs a breakpoint, so the emulator must
-- run with -debugger -interpreter.
--
-- BRIDGE = { state = path, input = path, max_frames = n, shots_dir = dir or
--            nil, shots_every = n, shots_from = n, layout = {...}, addr = {...} }

local ffi = require("ffi")
local B = BRIDGE
local L, A = B.layout, B.addr

PCSX.settings.emulator.Debug.Debug = true
PCSX.settings.spu.Speed = B.speed or 10 -- the sound output paces the emulator

local mem = ffi.cast("uint8_t*", PCSX.getMemPtr())
local last_flags = nil

local function in_ram(a, size)
    return a >= 0x80000000 and a + (size or 0) <= 0x80200000
end

local function rd(a, size, signed)
    local o = a - 0x80000000
    local v
    if size == 1 then
        v = mem[o]
        if signed and v >= 0x80 then v = v - 0x100 end
    elseif size == 2 then
        v = mem[o] + mem[o + 1] * 256
        if signed and v >= 0x8000 then v = v - 0x10000 end
    else
        v = mem[o] + mem[o + 1] * 0x100 + mem[o + 2] * 0x10000 + mem[o + 3] * 0x1000000
        if signed and v >= 0x80000000 then v = v - 0x100000000 end
    end
    return v
end

local function field(base, name)
    local f = L[name]
    return rd(base + f[1], f[2], f[3] == 1)
end

-- A field given as [word offset, shift, width] (emu_layout.c bits()).
local function bf(base, name)
    local f = L[name]
    return bit.band(bit.rshift(rd(base + f[1], 4, false), f[2]), bit.lshift(1, f[3]) - 1)
end

-- Floor height of a tile, as bot_state.c tile_height.
local function tile_height(map, x, z)
    local w = field(map, "cmap.width")
    local cells = map + L["cmap.size"]
    local blocks = cells + field(map, "cmap.unk6") * 4
    local cell = rd(cells + 2 * (z * w + x), 2, true)
    local sub = rd(blocks + bit.band(cell, 0x7FF) * 16 + 2 * 4 + 2, 1, true)
    local v = bit.band(sub + bit.rshift(bit.band(cell, 0xF800), 9), 0x7F)
    local h = bit.band((field(map, "cmap.unk4") - v * 2) * 8, 0x7FFF)
    if h >= 0x4000 then h = h - 0x8000 end -- the (short) cast
    if bit.band(sub, 0x80) ~= 0 then h = bit.bor(h, 0x8000) end
    return h
end

local last_map = nil

-- Doors, chests, cloudstones and (when it changed) the tile map, as
-- bot_state.c room_state.
local function room_state(parts)
    local r = A.vs_battle_roomData
    local list = {}
    local doors, n = field(r, "room.doors"), field(r, "room.doorsLen")
    if in_ram(doors, n) then
        for i = 0, n / L["warp.size"] - 1 do
            local w = doors + i * L["warp.size"]
            local locked = rd(A.vs_main_stateFlags + bf(w, "warp.unlockFlag"), 1, false)
                < bf(w, "warp.unlockValue")
            list[#list + 1] = string.format("[%d,%d,%d,%d,%d,%d,%d,%d]", bf(w, "warp.x"),
                bf(w, "warp.z"), bf(w, "warp.surface"), field(w, "warp.zndId"),
                field(w, "warp.mpdId"), locked and 1 or 0, bf(w, "warp.unlockFlag"),
                bf(w, "warp.unlockValue"))
        end
    end
    parts[#parts + 1] = ',"doors":[' .. table.concat(list, ",") .. "]"
    list = {}
    local da, nda = field(r, "room.sectionA"), field(r, "room.sectionALen")
    if in_ram(da, nda) then
        for i = 0, math.floor(nda / L["lockdoor.size"]) - 1 do
            local d = da + i * L["lockdoor.size"]
            list[#list + 1] = string.format("[%d,%d,%d,%d,%d,%d]", field(d, "lockdoor.x"),
                field(d, "lockdoor.z"), field(d, "lockdoor.state"), field(d, "lockdoor.key"),
                field(d, "lockdoor.unkE"), field(d, "lockdoor.unk12"))
        end
    end
    parts[#parts + 1] = ',"lockdoors":[' .. table.concat(list, ",") .. "]"
    list = {}
    local s13, n13 = field(r, "room.section13"), field(r, "room.section13Len")
    if in_ram(s13, n13) then
        for i = 0, math.floor(n13 / L["s13.size"]) - 1 do
            local c = s13 + i * L["s13.size"]
            local opened = rd(A.vs_main_stateFlags + field(c, "s13.unk10") + 0x3C0, 1, false) ~= 0
            list[#list + 1] = string.format("[%d,%d,%d,%d,%d,%d,%d,%d]", field(c, "s13.unk0"),
                field(c, "s13.unk2"), field(c, "s13.unk4"), field(c, "s13.unk6"),
                field(c, "s13.unk8"), field(c, "s13.unk10"), field(c, "s13.unk12"),
                opened and 1 or 0)
        end
    end
    parts[#parts + 1] = ',"chests":[' .. table.concat(list, ",") .. "]"
    list = {}
    local cs, ncs = field(r, "room.cloudstones"), field(r, "room.cloudstonesLen")
    if in_ram(cs, ncs) then
        for i = 0, math.floor(ncs / L["cs.size"]) - 1 do
            local c = cs + i * L["cs.size"]
            local wps = {}
            for k = 0, 3 do
                local wp = c + L["cs.waypoints"][1] + k * 16
                wps[#wps + 1] = string.format("[%d,%d,%d,%d]", rd(wp, 4, true), rd(wp + 4, 4, true),
                    rd(wp + 8, 4, true), rd(wp + 12, 4, true))
            end
            list[#list + 1] = string.format("[%d,%d,%d,%d,%d,%d,%d,%d,[%s]]",
                bit.arshift(field(c, "cs.x"), 12), bit.arshift(field(c, "cs.y"), 12),
                bit.arshift(field(c, "cs.z"), 12), bf(c, "cs.docked"), bf(c, "cs.toWaypoint"),
                bf(c, "cs.rider"), bf(c, "cs.needsRider"), bf(c, "cs.stopped"),
                table.concat(wps, ","))
        end
    end
    parts[#parts + 1] = ',"cloudstones":[' .. table.concat(list, ",") .. "]"

    local map = field(r, "room.collisionMap")
    if not in_ram(map, L["cmap.size"]) then return end
    local w, h = field(map, "cmap.width"), field(map, "cmap.height")
    local tiles = field(r, "room.tileMap")
    if w <= 0 or h <= 0 or w > 64 or h > 64 or not in_ram(tiles, w * h * 4) then return end
    local t = {}
    for i = 0, w * h - 1 do
        local tile = tiles + i * L["tile.size"]
        t[#t + 1] = string.char(48 + bf(tile, "tile.shape"), 65 + bf(tile, "tile.unk0_0"))
    end
    local key = string.format("%d,%d,%d,%d,", w, h, field(A.vs_battle_spawnPoint, "spawn.zndId"),
        field(A.vs_battle_spawnPoint, "spawn.mpdId")) .. table.concat(t)
    if key == last_map then return end
    last_map = key
    local hs = {}
    for i = 0, w * h - 1 do
        hs[#hs + 1] = tostring(tile_height(map, i % w, math.floor(i / w)))
    end
    parts[#parts + 1] = string.format(',"map":{"w":%d,"h":%d,"tiles":"%s","heights":[%s]}', w, h,
        table.concat(t), table.concat(hs, ","))
end

-- All actors, as bot_state.c's "actors".
local function actors_state(parts)
    local list = {}
    for i = 0, 15 do
        local a = rd(A.vs_battle_actors + 4 * i, 4, false)
        local m = rd(A.D_800F4538 + 4 * i, 4, false)
        local o = rd(A.D_800F45E0 + 4 * i, 4, false)
        if in_ram(a, L["actor.size"]) then
            local head = string.format("%d,%d,%d,%d", i, field(a, "actor.id"),
                field(a, "actor.subType"), field(a, "actor.role"))
            if in_ram(m, L["model.size"]) then
                list[#list + 1] = string.format("[%s,%d,%d,%d,%d,%d,-1]", head, bf(a, "actor.tileX"),
                    bf(a, "actor.tileZ"), field(m, "model.x"), field(m, "model.y"), field(m, "model.z"))
            elseif in_ram(o, L["obj.size"]) then
                list[#list + 1] = string.format("[%s,%d,%d,%d,%d,%d,%d]", head, bf(o, "obj.tileX"),
                    bf(o, "obj.tileZ"), field(o, "obj.x"), field(o, "obj.y"), field(o, "obj.z"),
                    bf(o, "obj.type"))
            else
                list[#list + 1] = string.format("[%s,%d,%d,null,null,null,-1]", head,
                    bf(a, "actor.tileX"), bf(a, "actor.tileZ"))
            end
        end
    end
    parts[#parts + 1] = ',"actors":[' .. table.concat(list, ",") .. "]"
end

local function state(frame)
    local inGame = rd(A.inGame, 4, true)
    local parts = { string.format('{"frame":%d,"in_game":%d', frame, inGame) }
    if inGame == 0 then
        return parts[1] .. "}"
    end
    local ui = rd(A.D_800F196C, 4, false)
    parts[#parts + 1] = string.format(
        ',"event":%d,"ui":%d,"room":[%d,%d],"particles":[%d,%d],"menu":%d,"effect":%d',
        rd(A.eventState, 2, true), ui,
        field(A.vs_battle_spawnPoint, "spawn.zndId"), field(A.vs_battle_spawnPoint, "spawn.mpdId"),
        rd(A.D_800F55F8, 4, true), rd(A.D_800F55F0, 4, true),
        field(A.vs_battle_menuState, "menu.currentMenu"), field(A.D_800F5230, "effect.effectId"))

    if B.qa_one_hit then
        -- As bot_state.c (--qa-one-hit): enemies at 1 HP, any hit kills
        -- through the game's own damage and death code.
        for i = 1, 15 do
            local a = rd(A.vs_battle_actors + 4 * i, 4, false)
            if in_ram(a, L["actor.size"]) and bit.band(field(a, "actor.role"), 4 + 8) ~= 0 then
                local st = field(a, "actor.stats")
                if in_ram(st, L["stats.size"]) and field(st, "stats.currentHP") > 1 then
                    local o = st + L["stats.currentHP"][1] - 0x80000000
                    mem[o], mem[o + 1] = 1, 0
                end
            end
        end
    end
    local ashley = rd(A.vs_battle_actors, 4, false)
    if in_ram(ashley, L["actor.size"]) then
        local stats = field(ashley, "actor.stats")
        if B.qa_hp and in_ram(stats, L["stats.size"]) and (field(stats, "stats.maxHP") ~= B.qa_hp
                or field(stats, "stats.currentHP") < math.floor(B.qa_hp / 4)) then
            -- As bot_state.c (--qa-hp N): max and current HP become N.
            for _, f in ipairs({"stats.maxHP", "stats.currentHP"}) do
                local o = stats + L[f][1] - 0x80000000
                mem[o], mem[o + 1] = B.qa_hp % 256, math.floor(B.qa_hp / 256)
            end
        end
        if B.qa_mp and in_ram(stats, L["stats.size"]) and (field(stats, "stats.maxMP") ~= B.qa_mp
                or field(stats, "stats.currentMP") < math.floor(B.qa_mp / 2)) then
            -- As bot_state.c (--qa-mp N): max and current MP become N.
            for _, f in ipairs({"stats.maxMP", "stats.currentMP"}) do
                local o = stats + L[f][1] - 0x80000000
                mem[o], mem[o + 1] = B.qa_mp % 256, math.floor(B.qa_mp / 256)
            end
        end
        if in_ram(stats, L["stats.size"]) then
            parts[#parts + 1] = string.format(',"hp":[%d,%d],"mp":[%d,%d],"delay":%d,"risk":%d,"status":%d',
                field(stats, "stats.currentHP"), field(stats, "stats.maxHP"),
                field(stats, "stats.currentMP"), field(stats, "stats.maxMP"),
                field(stats, "stats.actionDelay"), field(stats, "stats.risk"),
                field(stats, "stats.statuses"))
            -- As bot_state.c: [shield, accessory, [armour of the 6 limbs]].
            local limbs = {}
            for i = 0, 5 do
                limbs[#limbs + 1] = tostring(field(stats + i * L["stats.limbSize"],
                    "stats.limb0ArmorId"))
            end
            parts[#parts + 1] = string.format(',"equip":[%d,%d,[%s]]',
                field(stats, "stats.shieldId"), field(stats, "stats.accessoryId"),
                table.concat(limbs, ","))
            if B.qa_learn or B.qa_learn_all then
                -- As bot_state.c qa_learn (--qa-learn): unlocked bit, the
                -- saved bitmap, and the arts count of a break art's category.
                local want = {}
                for _, i in ipairs(B.qa_learn or {}) do want[i] = true end
                local f = L["action.unlocked"]
                for i = 1, 255 do
                    local base = A.vs_main_actions + i * L["action.size"]
                    local art = i >= 184 and i < 224
                    local t = bf(base, "action.type")
                    if want[i] or (B.qa_learn_all and (art or (i < 141 and (t == 1 or t == 2)))) then
                        local o = base + f[1] - 0x80000000 + math.floor(f[2] / 8)
                        mem[o] = bit.bor(mem[o], bit.lshift(1, f[2] % 8))
                        local m = A.vs_main_actionsLearned + math.floor(i / 8) - 0x80000000
                        mem[m] = bit.bor(mem[m], bit.rshift(0x80, i % 8))
                        if art then
                            local cat = (math.floor((i - 184) / 4) + 1) % 10
                            local level = (i - 184) % 4 + 1
                            local o2 = A.vs_main_artsStatus + L["arts.learned"][1] + cat - 0x80000000
                            if mem[o2] < level then mem[o2] = level end
                        end
                    end
                end
            end
            -- As bot_state.c: learned actions, mapped abilities, chain timing.
            local learned = {}
            for i = 0, 255 do
                if bf(A.vs_main_actions + i * L["action.size"], "action.unlocked") ~= 0 then
                    learned[#learned + 1] = tostring(i)
                end
            end
            local c, d = L["settings.chain"][1], L["settings.defense"][1]
            local s = A.vs_main_settings
            parts[#parts + 1] = string.format(
                ',"learned":[%s],"chain_map":[%d,%d,%d,%d],"defense_map":[%d,%d,%d,%d]',
                table.concat(learned, ","), rd(s + c, 1, true), rd(s + c + 1, 1, true),
                rd(s + c + 2, 1, true), rd(s + c + 3, 1, true), rd(s + d, 1, true),
                rd(s + d + 1, 1, true), rd(s + d + 2, 1, true), rd(s + d + 3, 1, true))
            -- As bot_state.c "arts": [category, arts learned, kills with the
            -- category, kills for the next art (0: all), total kills].
            local wc = field(ashley, "actor.weaponCategory")
            local cat = wc % 10
            local a = A.vs_main_artsStatus
            local got = rd(a + L["arts.learned"][1] + cat, 1, false)
            if B.qa_arts_ready and got < 4 then
                -- As bot_state.c qa_arts_ready (--qa-arts-ready): kills one
                -- below the next art's requirement.
                local want = rd(A.vs_main_artsPointsRequirements + (cat * 4 + got) * 2, 2, false) - 1
                local o = a + L["arts.kills"][1] + cat * 2 - 0x80000000
                if mem[o] + mem[o + 1] * 256 < want then
                    mem[o], mem[o + 1] = want % 256, math.floor(want / 256)
                end
            end
            parts[#parts + 1] = string.format(',"arts":[%d,%d,%d,%d,%d]', wc, got,
                rd(a + L["arts.kills"][1] + cat * 2, 2, false),
                got < 4 and rd(A.vs_main_artsPointsRequirements + (cat * 4 + got) * 2, 2, false) or 0,
                rd(a + L["arts.total"][1], 2, false))
            local p = rd(A.D_800F19CC, 4, false)
            if p ~= 0 and in_ram(p, L["chain.size"]) then
                local hits = rd(p + L["chain.hits"], 4, false)
                local action = p + L["chain.actions"] + (hits % 4) * L["chain.actionSize"]
                local index = bit.band(rd(action + L["chain.actionIndex"], 2, false), 0xFF)
                parts[#parts + 1] = string.format(',"chain":[%d,%d,%d,%d,%d,%d,%d,%d]',
                    hits, rd(p + L["chain.timer"], 2, false),
                    rd(p + L["chain.window"], 2, false), rd(p + L["chain.attempted"], 1, true),
                    rd(p + L["chain.successful"], 1, true), rd(p + L["chain.previous"], 1, true),
                    rd(action + L["chain.source"], 1, false),
                    bf(A.vs_main_actions + index * L["action.size"], "action.type"))
            end
        end
    end
    local model = rd(A.D_800F4538, 4, false)
    if in_ram(model, L["model.size"]) then
        local wd = L["model.weaponDrawn"]
        parts[#parts + 1] = string.format(',"pos":[%d,%d,%d],"drawn":%d,"facing":%d,"carrying":%d',
            field(model, "model.x"), field(model, "model.y"), field(model, "model.z"),
            (bit.band(rd(model + wd[1], 1, false), wd[2]) ~= 0) and 1 or 0,
            bit.band(field(model, "model.facing"), 0xFFF), bf(model, "model.carrying"))
    end

    local enemies = {}
    for i = 1, 15 do
        local a = rd(A.vs_battle_actors + 4 * i, 4, false)
        local m = rd(A.D_800F4538 + 4 * i, 4, false)
        if in_ram(a, L["actor.size"]) then
            local stats = field(a, "actor.stats")
            local role = field(a, "actor.role")
            if in_ram(stats, L["stats.size"]) and bit.band(role, L["role.enemies"]) ~= 0 then
                if in_ram(m, L["model.size"]) then
                    enemies[#enemies + 1] = string.format("[%d,%d,%d,%d,%d,%d,%d]", i,
                        field(stats, "stats.currentHP"), field(stats, "stats.maxHP"),
                        field(m, "model.x"), field(m, "model.y"), field(m, "model.z"), role)
                else
                    enemies[#enemies + 1] = string.format("[%d,%d,%d,null,null,null,%d]", i,
                        field(stats, "stats.currentHP"), field(stats, "stats.maxHP"), role)
                end
            end
        end
    end
    parts[#parts + 1] = ',"enemies":[' .. table.concat(enemies, ",") .. "]"

    -- The target sphere's list, as bot_state.c (146C.c D_800F19CC_t field
    -- offsets: unk298C chosen, unk298D the live cursor, unk29C0 entries of 24 bytes, unk2C00 count).
    local t = rd(A.D_800F19CC, 4, false)
    if in_ram(t, 0x2C02) then
        local n = math.min(rd(t + 0x2C00, 2, false), 23)
        local list = {}
        for k = 0, n - 1 do
            local e = t + 0x29C0 + 24 * k
            list[#list + 1] = string.format("[%d,%d,%d]", rd(e + 9, 1, false), rd(e + 10, 1, true),
                rd(e + 14, 2, false))
        end
        parts[#parts + 1] = string.format(',"sphere":[%d,[%s],%d]', rd(t + 0x298C, 1, false),
            table.concat(list, ","), rd(t + 0x298D, 1, false))
    end

    actors_state(parts)
    room_state(parts)

    local items = {}
    local misc = A.vs_main_inventory + L["inventory.misc"][1]
    for i = 0, L["inventory.misc"][2] / L["misc.size"] - 1 do
        local e = misc + i * L["misc.size"]
        local id, count = field(e, "misc.id"), field(e, "misc.count")
        if id ~= 0 and count > 0 and count < 128 then
            items[#items + 1] = string.format("[%d,%d]", id, count)
        end
    end
    parts[#parts + 1] = ',"items":[' .. table.concat(items, ",") .. "]"
    -- As bot_state.c weapons: [blade id, blade category, grip id, equipped]
    -- in menu order (inventoryIndices.weapons, 1-based slots).
    local inv, ws = A.vs_main_inventory, {}
    local wsz, bsz, gsz = L["inventory.weapons"][2], L["inventory.blades"][2], L["inventory.grips"][2]
    for i = 0, 7 do
        local slot = rd(A.vs_main_inventoryIndices + L["indices.weapons"][1] + i, 1, false)
        if slot >= 1 and slot <= 8 then
            local w = inv + L["inventory.weapons"][1] + (slot - 1) * wsz
            local blade, grip = field(w, "weapon.blade"), field(w, "weapon.grip")
            if blade >= 1 and blade <= 16 then
                local b = inv + L["inventory.blades"][1] + (blade - 1) * bsz
                local gid = 0
                if grip ~= 0 then
                    gid = field(inv + L["inventory.grips"][1] + bit.band(grip - 1, 15) * gsz, "grip.id")
                end
                ws[#ws + 1] = string.format("[%d,%d,%d,%d]", field(b, "blade.id"),
                    field(b, "blade.category"), gid, field(w, "weapon.isEquipped"))
            end
        end
    end
    parts[#parts + 1] = ',"weapons":[' .. table.concat(ws, ",") .. "]"
    -- As bot_state.c blades: [index, id, category, material, assembled,
    -- STR, INT, AGI, max DP, max PP, damage type, DP, PP] in bag order.
    local bl = {}
    for i = 0, 15 do
        local isz = L["indices.blades"][2]
        local index = rd(A.vs_main_inventoryIndices + L["indices.blades"][1] + isz * i, isz, false)
        if index >= 1 and index <= 16 then
            local b = inv + L["inventory.blades"][1] + (index - 1) * bsz
            bl[#bl + 1] = string.format("[%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d]", index,
                field(b, "blade.id"), field(b, "blade.category"), field(b, "blade.material"),
                field(b, "blade.assembled"), field(b, "blade.strength"),
                field(b, "blade.intelligence"), field(b, "blade.agility"),
                field(b, "blade.maxDp"), field(b, "blade.maxPp"), field(b, "blade.damageType"),
                field(b, "blade.currentDp"), field(b, "blade.currentPp"))
        end
    end
    parts[#parts + 1] = ',"blades":[' .. table.concat(bl, ",") .. "]"
    -- As bot_state.c armor [index, id, category, limb, STR, INT, material,
    -- DP, max DP] and shields [index, id, equipped, STR, INT, material, DP,
    -- max DP], bag order.
    local function armor_row(a)
        return field(a, "armor.id"), field(a, "armor.category"), field(a, "armor.limb"),
            field(a, "armor.strength"), field(a, "armor.intelligence"), field(a, "armor.material"),
            field(a, "armor.currentDp"), field(a, "armor.maxDp")
    end
    local ar, sh = {}, {}
    local asz, ssz = L["inventory.armor"][2], L["inventory.shields"][2]
    for i = 0, 15 do
        local index = rd(A.vs_main_inventoryIndices + L["indices.armor"][1] + i, 1, false)
        if index >= 1 and index <= 16 then
            local id, cat, limb, str, int, mat, dp, mdp = armor_row(inv + L["inventory.armor"][1] + (index - 1) * asz)
            ar[#ar + 1] = string.format("[%d,%d,%d,%d,%d,%d,%d,%d,%d]", index, id, cat, limb, str, int,
                mat, dp, mdp)
        end
    end
    for i = 0, 7 do
        local index = rd(A.vs_main_inventoryIndices + L["indices.shields"][1] + i, 1, false)
        if index >= 1 and index <= 8 then
            local s = inv + L["inventory.shields"][1] + (index - 1) * ssz
            local id, _, _, str, int, mat, dp, mdp = armor_row(s + L["shield.base"][1])
            sh[#sh + 1] = string.format("[%d,%d,%d,%d,%d,%d,%d,%d]", index, id,
                field(s, "shield.isEquipped"), str, int, mat, dp, mdp)
        end
    end
    parts[#parts + 1] = ',"armor":[' .. table.concat(ar, ",") .. '],"shields":[' .. table.concat(sh, ",") .. "]"
    local sb = field(A.vs_battle_roomData, "room.sectionB")
    if in_ram(sb, 4) and field(sb, "sectionB.isWorkshop") ~= 0 then
        parts[#parts + 1] = string.format(',"workshop":%d', field(sb, "sectionB.isWorkshop"))
    end
    -- As bot_state.c rows: the menu rows on screen.
    local items = rd(A.vs_battle_menuItems, 4, false)
    if in_ram(items, 40 * L["menuItem.size"]) then
        local rows = {}
        for i = 0, 39 do
            local m = items + i * L["menuItem.size"]
            if field(m, "menuItem.state") ~= 0 then
                rows[#rows + 1] = string.format("[%d,%d,%d]", i, field(m, "menuItem.y"),
                    field(m, "menuItem.highlighted"))
            end
        end
        parts[#parts + 1] = ',"rows":[' .. table.concat(rows, ",") .. "]"
    end
    -- As bot_state.c ability_first (MENU2's static; menu 3 runs MENU2).
    if bit.band(field(A.vs_battle_menuState, "menu.currentMenu"), 0x3F) == 3 then
        parts[#parts + 1] = string.format(',"ability_first":%d', rd(A.firstAbility, 1, true))
    end
    -- As bot_state.c misc_list, while the items shortcut list is open (menu
    -- 4: MAINMENU, whose statics these are, is loaded; also menu 1, the
    -- spell lists of MENU0, which are MAINMENU item lists).
    local text, row = rd(A.itemsText, 4, false), rd(A.selectedRow, 4, true)
    local menu = field(A.vs_battle_menuState, "menu.currentMenu")
    if (menu == 4 or bit.band(menu, 0x3F) == 1) and in_ram(text) and row >= 0 then
        local ids = {}
        local order = A.vs_main_inventoryIndices + L["indices.misc"][1]
        for i = 0, 63 do
            local index = rd(order + i, 1, false)
            if index == 0 then break end
            ids[#ids + 1] = tostring(field(misc + (index - 1) * L["misc.size"], "misc.id"))
        end
        parts[#parts + 1] = string.format(',"misc_list":[%d,[%s]]',
            row + rd(A.subMenuPage, 1, true), table.concat(ids, ","))
    end
    local hex = {}
    for i = 0, L["flags.size"] - 1 do
        hex[#hex + 1] = string.format("%02x", rd(A.vs_main_stateFlags + i, 1, false))
    end
    hex = table.concat(hex)
    if hex ~= last_flags then
        last_flags = hex
        parts[#parts + 1] = ',"flags":"' .. hex .. '"'
    end
    parts[#parts + 1] = "}"
    return table.concat(parts)
end

-- PadRead bit (bot) -> emulator button: the PadRead word has the two bytes
-- of the hardware pad word swapped.
local pad = PCSX.SIO0.slots[1].pads[1]
local held = 0
local function set_buttons(buttons)
    for b = 0, 15 do
        local mask = bit.lshift(1, b)
        local hw = (b + 8) % 16
        if bit.band(buttons, mask) ~= bit.band(held, mask) then
            if bit.band(buttons, mask) ~= 0 then pad.setOverride(hw) else pad.clearOverride(hw) end
        end
    end
    held = buttons
end

local function write_shot(frame)
    local shot = PCSX.GPU.takeScreenShot()
    local w, h = tonumber(shot.width), tonumber(shot.height)
    local data = tostring(shot.data)
    local out = {}
    for i = 1, w * h * 2, 2 do
        local v = data:byte(i) + data:byte(i + 1) * 256
        out[#out + 1] = string.char(bit.lshift(bit.band(v, 31), 3),
            bit.lshift(bit.band(bit.rshift(v, 5), 31), 3), bit.lshift(bit.band(bit.rshift(v, 10), 31), 3))
    end
    local f = io.open(string.format("%s/frame_%06d.ppm", B.shots_dir, frame), "wb")
    f:write(string.format("P6\n%d %d\n255\n", w, h), table.concat(out))
    f:close()
end

local stateOut = io.open(B.state, "w") -- same order as the port: state first
local inputIn = io.open(B.input, "r")
local frame = 0

local function exchange()
    stateOut:write(state(frame), "\n")
    stateOut:flush()
    local line = inputIn:read("*l")
    if line == nil then
        PCSX.quit(0)
        return
    end
    set_buttons(tonumber(line) or 0)
end

local function on_vsync()
    local mode = PCSX.getRegisters().GPR.n.a0
    if mode >= 0x80000000 or mode == 1 then
        return true -- counter reads, not a frame
    end
    exchange()
    if B.shots_dir and frame >= (B.shots_from or 0) and frame % B.shots_every == 0 then
        write_shot(frame)
    end
    if B.ram_dump and frame % 30 == 0 then
        -- The editor's PS1 column reads this: 2 MiB of RAM then the frame
        -- (int32), written aside then renamed so it never reads half a dump.
        local tmp = B.ram_dump .. ".tmp"
        local f = io.open(tmp, "wb")
        if f then
            f:write(ffi.string(mem, 0x200000))
            f:write(string.char(frame % 256, math.floor(frame / 256) % 256, math.floor(frame / 65536) % 256, 0))
            f:close()
            os.rename(tmp, B.ram_dump)
        end
    end
    frame = frame + 1
    if frame >= B.max_frames then
        PCSX.quit(0)
    end
    return true -- keep running (false would pause the emulator)
end

-- An error would silently delete the breakpoint and leave the bot waiting:
-- end the run instead (the message goes to the game log).
vsyncBreakpoint = PCSX.addBreakpoint(A.VSync, "Exec", 4, "bot frame", function()
    local ok, result = pcall(on_vsync)
    if not ok then
        print("bridge: error: " .. tostring(result))
        PCSX.quit(1)
        return true
    end
    return result
end)
print("bridge: ready")
