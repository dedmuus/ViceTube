-- ViceTube TV test v0.33 (step 2 of the ViceTube plan).
-- Finds TVs near you and tries to put a test picture on the TV's own screen.
-- Everything it learns goes to vise.log, lines start with "[ViceTube]".
--
-- Keys (keyboard):
--   NUMPAD1  look: sit facing the TV, press it. Checks what is in the middle of your screen
--   NUMPAD5  list objects near you that have a screen (if NUMPAD1 hit a wall)
--   NUMPAD4  old scan: search the prop list for TVs near you
--   NUMPAD2  test picture on YOUR screen (checks drawing works at all)
--   NUMPAD3  ViceTube channel on/off + plays a test YouTube video with sound
--   NUMPAD9  ViceTube channel on/off + plays the test clip (clip.mp4, with beeps)
--   NUMPAD8  open/close the ViceTube phone app (also opens from its phone tile)
--   NUMPAD7  (app open) switch how the app is drawn on the phone: own screen / phone's screen
--   NUMPAD6  single ways, one per press
--   NUMPAD0  stop all tests and clean up
--
-- Safe to delete at any time. It changes nothing saved in your game.

local N = vise.native
local SPRITE_SIG = "u64,u64,f32,f32,f32,f32,f32,i32,i32,i32,i32,f32,f32,f32,f32->"
-- Our own pictures (picture_rgba = a dictionary holding one texture named joaat(name)):
-- drawn like VISE's ui_kit does, called by hash.
local SCRIPT_SPRITE = "0x9F47B86CD5A28148" -- GRAPHICS::_DRAW_SCRIPT_SPRITE_WITH_UV
local SCRIPT_SPRITE_SIG = "u64,u32,f32,f32,f32,f32,f32,i32,i32,i32,i32,f32,f32,f32,f32->"
local PIC_NAME = "vicetube_tv_test"
-- A stock phone wallpaper: a picture the game can always draw (see VISE docs/ui/pictures.md).
local STOCK_PIC = vise.mm3_64("phone_home_background_01")
local SCAN_RADIUS = 25.0
local MODELS_PER_TICK = 150

-- VISE lets a script write 16 log lines per tick, so lines wait in a queue.
local log_queue: { string } = {}
local log_dropped = 0
local function log(msg: string)
    if #log_queue >= 3000 then
        log_dropped += 1
        return
    end
    log_queue[#log_queue + 1] = "[ViceTube] " .. msg
end
local function flush_log()
    local n = math.min(#log_queue, 12)
    if n == 0 then
        if log_dropped > 0 then
            vise.log(string.format("[ViceTube] (%d log lines skipped)", log_dropped))
            log_dropped = 0
        end
        return
    end
    for i = 1, n do
        vise.log(log_queue[i])
    end
    local rest = {}
    for i = n + 1, #log_queue do
        rest[#rest + 1] = log_queue[i]
    end
    log_queue = rest
end

local function say(msg: string)
    vise.log("[ViceTube] " .. msg) -- important lines skip the queue
    pcall(vise.subtitle.show, "ViceTube test: " .. msg, 6000)
end

local function call(name: string, sig: string, ...: any): (boolean, ...any)
    return pcall(N.call, name, sig, ...)
end

local function hex(h: string): string
    -- 16-byte handle to readable hex
    local out = {}
    for i = 1, #h do
        out[#out + 1] = string.format("%02X", string.byte(h, i))
    end
    return table.concat(out)
end

------------------------------------------------------------------------
-- Model list (VISE menu's prop catalog, 4774 models)
------------------------------------------------------------------------
-- Loaded only for the old scan (NUMPAD4), so the look test works without the lib files.
local HASHES: string = ""
local NAMES: { string } = {}
local MODEL_COUNT = 0
local function load_catalog(): boolean
    if MODEL_COUNT > 0 then return true end
    local okh, h = pcall(require, "vicetube_props_hash")
    local okn, names = pcall(require, "vicetube_props_name")
    if not (okh and okn) then return false end
    HASHES = h
    for line in string.gmatch(names, "[^\n]+") do
        NAMES[#NAMES + 1] = line
    end
    MODEL_COUNT = math.floor(#HASHES / 16)
    return true
end

local function model_hash(i: number): string
    return "0x" .. string.sub(HASHES, (i - 1) * 16 + 1, i * 16)
end

------------------------------------------------------------------------
-- State
------------------------------------------------------------------------
type Screen = {
    model: string,
    name: string,
    rt_count: number,
    pin: number?,
    entity: string?,
    x: number, y: number, z: number,
    ids: { [string]: number }, -- way name -> render id
}

local scan = { active = false, next = 1, rt_models = {} :: { number }, px = 0, py = 0, pz = 0 }
local screens: { Screen } = {}
local pins: { number } = {}
-- Map pins finish a few ticks after they are asked for.
type PendingPin = { pin: number, model: string, name: string, rt_count: number, until_ms: number }
local pending: { PendingPin } = {}
local allocated: { number } = {}
local screen_test = false
local tv_way = 0 -- 0 = off
local ways: { { label: string, id: number, screen: Screen, skip: boolean, mode: string } } = {}
local skipped: { [string]: boolean } = {} -- entities whose default screen we turned off
local sound_changed: { [string]: string } = {}
local our_pic: string? = nil
local show = { on = false, i = 0, started = 0.0, own = 0, own_q = 0 }
local clock_ms = 0.0 -- game time from the tick's dt
local CARD_NAME = "vicetube_card"
local CARD_W, CARD_H = 320, 180
local card_buf: buffer? = nil
local paused_binks: { number } = {}
-- Video from the vicetube-video plugin: it uploads each frame as the picture "vicetube_frame".
local FRAME_NAME = "vicetube_frame"
local FRAME_KEY = vise.mm3_64(FRAME_NAME)
local video = { state = "none", why = "" }
local card_row = 0
local chan = { on = false, rt = 0, card = nil :: string?, tv = nil :: string?, tvs = {} :: { string }, tv_live = {} :: { [string]: boolean }, next_check = 0.0, lent = false, next_pick = 0.0, free_at = 0.0, logged = false, user_paused = false, tuned = true, flip = 0, flip_at = 0.0, near = false, pos = 0, entry = "right", nch = 3, snap_at = 0.0, snap_dir = "" }

local MODES = {
    { mode = "ours", label = "our picture" },
    { mode = "quiet", label = "our picture + TV sound to 0" },
    { mode = "off", label = "our picture + TV sound off" },
}

local function rebuild_ways()
    ways = {}
    for _, sc in screens do
        if sc.entity then
            for label, id in sc.ids do
                for _, m in MODES do
                    if #ways >= 30 then return end
                    ways[#ways + 1] = { label = m.label .. " (" .. label .. ")", id = id, screen = sc, skip = true, mode = m.mode }
                end
            end
        end
    end
end

------------------------------------------------------------------------
-- Scan
------------------------------------------------------------------------
local function start_scan()
    if not load_catalog() then
        say("old scan needs the lib files (not needed for NUMPAD1)")
        return
    end
    local ok, ped = call("PLAYER::PLAYER_PED_ID", "->h")
    if not ok or not N.handle_valid(ped) then
        say("can't find the player")
        return
    end
    local okc, x, y, z = call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", ped, true)
    if not okc then
        say("can't read your position")
        return
    end
    scan.active, scan.next, scan.rt_models = true, 1, {}
    scan.px, scan.py, scan.pz = x, y, z
    screens = {}
    pending = {}
    local oki, interior = call("INTERIOR::GET_INTERIOR_FROM_ENTITY", "h->i32", ped)
    log("interior id: " .. (oki and tostring(interior) or "err"))
    log(string.format("scan start at %.1f %.1f %.1f, %d models", x, y, z, MODEL_COUNT))
    say("scanning...")
end

-- Fills in a screen's render ids and position from its entity and/or map pin.
local function describe_screen(sc: Screen)
    if sc.entity then
        local okc, x, y, z = call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", sc.entity, false)
        if okc then sc.x, sc.y, sc.z = x, y, z end
    end
    for s = 0, sc.rt_count - 1 do
        if sc.pin then
            local okr, rid = call("GRAPHICS::_GET_SCRIPT_RENDER_ID_OF_MAP_ENTITY", "i32,i32->i32", sc.pin, s)
            local okm, mh = call("ENTITY::_GET_RENDERTARGET_HASH_OF_MAP_ENTITY", "i32,i32->u32", sc.pin, s)
            log(string.format("  map slot %d: render_id=%s rt=%s", s,
                okr and tostring(rid) or "err", okm and string.format("0x%08X", mh) or "err"))
            if okr and type(rid) == "number" and rid > 0 then
                sc.ids["map_slot" .. s] = rid
            end
        end
        if sc.entity then
            local oki, eid = call("HUD::_GET_ENTITY_RENDER_TARGET_ID", "h,i32->i32", sc.entity, s)
            local okh, eh = call("ENTITY::_GET_RENDERTARGET_HASH_OF_ENTITY", "h,i32->u32", sc.entity, s)
            local okr2, ready = call("ENTITY::_ENTITY_IS_RENDER_TARGET_OF_TYPE_READY", "h,i32->b", sc.entity, s)
            log(string.format("  entity %s slot %d: render_id=%s rt=%s ready=%s", hex(sc.entity), s,
                oki and tostring(eid) or "err", okh and string.format("0x%08X", eh) or "err",
                okr2 and tostring(ready) or "err"))
            if oki and type(eid) == "number" and eid > 0 then
                sc.ids["entity_slot" .. s] = eid
            end
        end
    end
    log(string.format("  FOUND %s (%s) at %.1f %.1f %.1f, %.1f m away", sc.name, sc.pin and "map" or "object",
        sc.x, sc.y, sc.z, math.sqrt((sc.x - scan.px) ^ 2 + (sc.y - scan.py) ^ 2 + (sc.z - scan.pz) ^ 2)))
    screens[#screens + 1] = sc
end


local function look_at_model(i: number)
    local m = model_hash(i)
    local ok, n = call("GRAPHICS::_GET_RENDERTARGET_NUM_OF_MODEL", "u64->u32", m)
    if not ok or type(n) ~= "number" or n <= 0 or n > 8 then
        return
    end
    scan.rt_models[#scan.rt_models + 1] = i
    local okh, rh = call("GRAPHICS::_GET_RENDERTARGET_HASH_OF_MODEL", "u64,i32->u32", m, 0)
    local name = NAMES[i] or "?"

    -- A placed object (script or world object) of this model near the player?
    local oko, obj = call("OBJECT::GET_CLOSEST_OBJECT_OF_TYPE", "v3,f32,u64,b,b->h",
        scan.px, scan.py, scan.pz, SCAN_RADIUS, m, false, false)
    if oko and N.handle_valid(obj) then
        log(string.format("object %s found (rt 0x%08X)", name, okh and rh or 0))
        describe_screen({ model = m, name = name, rt_count = n, pin = nil, entity = obj, x = 0, y = 0, z = 0, ids = {} })
    end

    -- A map entity (part of the building)? Pinning is asynchronous: check it over the next ticks.
    local okp, pin = call("ENTITY::PIN_CLOSEST_MAP_ENTITY", "u64,v3,i32->i32", m, scan.px, scan.py, scan.pz, math.floor(SCAN_RADIUS))
    if okp and type(pin) == "number" and pin > 0 then
        pending[#pending + 1] = { pin = pin, model = m, name = name, rt_count = n, until_ms = vise.perf.now_ms() + 4000 }
    end
end

local function poll_pins()
    local still: { PendingPin } = {}
    local now = vise.perf.now_ms()
    for _, p in pending do
        local okq, pinned = call("ENTITY::IS_MAP_ENTITY_PINNED", "i32->b", p.pin)
        if okq and pinned then
            pins[#pins + 1] = p.pin
            log(string.format("map entity %s pinned (pin %d)", p.name, p.pin))
            local sc: Screen = { model = p.model, name = p.name, rt_count = p.rt_count, pin = p.pin, entity = nil, x = 0, y = 0, z = 0, ids = {} }
            local oke, ent = call("ENTITY::_GET_PHYSICAL_ENTITY_OF_PINNED_MAP_ENTITY", "i32->h", p.pin)
            if oke and N.handle_valid(ent) then sc.entity = ent end
            describe_screen(sc)
        elseif now < p.until_ms then
            still[#still + 1] = p
        else
            call("ENTITY::_UNPIN_MAP_ENTITY", "i32->", p.pin) -- nothing of that model nearby
        end
    end
    pending = still
end

local function finish_scan()
    scan.active = false
    rebuild_ways()
    local names = {}
    for _, i in scan.rt_models do names[#names + 1] = NAMES[i] or "?" end
    log("models with screens: " .. table.concat(names, ", "))
    say(string.format("scan done: %d models have screens, %d near you, %d ways to try (NUMPAD3)",
        #scan.rt_models, #screens, #ways))
end

local function scan_tick()
    if scan.next <= MODEL_COUNT then
        local last = math.min(scan.next + MODELS_PER_TICK - 1, MODEL_COUNT)
        for i = scan.next, last do
            look_at_model(i)
        end
        scan.next = last + 1
    end
    poll_pins()
    if scan.next > MODEL_COUNT and #pending == 0 then
        finish_scan()
    end
end

------------------------------------------------------------------------
-- Look: one invisible line from the camera, straight ahead
------------------------------------------------------------------------
local LOOK_DISTANCE = 15.0

-- Logs an entity and, if its model has screens, adds it as a TV to try.
-- TV models seen so far (Y apartments, found with the look test). Each TV the
-- look finds is added, so it is found by itself next time.
local KNOWN_TVS: { string } = { "0x2EDB4C399C8BFAD6", "0xD7D2BDD6378113FE" }
local TV_FIND_RADIUS = 20.0
-- where TVs were found (game coordinates); each TV the look finds is added
local TV_SPOTS: { { number } } = { { 2011.50, 1598.52, 25.28 }, { 2002.30, 1594.78, 26.23 } }

local function remember_tv_spot(x: number, y: number, z: number)
    for _, p in ipairs(TV_SPOTS) do
        if math.abs(p[1] - x) < 0.5 and math.abs(p[2] - y) < 0.5 and math.abs(p[3] - z) < 0.5 then return end
    end
    table.insert(TV_SPOTS, { x, y, z })
    log(string.format("remembered a TV at %.2f %.2f %.2f", x, y, z))
end

local function remember_tv_model(m: string)
    if string.sub(m, 1, 2) ~= "0x" then return end
    for _, k in ipairs(KNOWN_TVS) do
        if string.upper(k) == string.upper(m) then return end
    end
    table.insert(KNOWN_TVS, m)
    log("remembered TV model " .. m)
end

local function check_entity(ent: string, why: string): boolean
    local okm, model = call("ENTITY::GET_ENTITY_MODEL", "h->u64", ent)
    local okt, etype = call("ENTITY::GET_ENTITY_TYPE", "h->i32", ent)
    local m = okm and tostring(model) or "err"
    local okn, n = false, 0
    if okm then
        okn, n = call("GRAPHICS::_GET_RENDERTARGET_NUM_OF_MODEL", "u64->u32", model)
    end
    local okc, x, y, z = call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", ent, false)
    log(string.format("%s: entity %s type %s model %s screens %s at %s", why, hex(ent),
        okt and tostring(etype) or "err", m, okn and tostring(n) or "err",
        okc and string.format("%.2f %.2f %.2f", x, y, z) or "?"))
    if not (okn and type(n) == "number" and n > 0 and n <= 8) then
        return false
    end
    remember_tv_model(m)
    if okc then remember_tv_spot(x, y, z) end
    for _, sc in screens do
        if sc.entity == ent then return true end
    end
    describe_screen({ model = m, name = "model " .. m, rt_count = n, pin = nil, entity = ent,
        x = okc and x or 0, y = okc and y or 0, z = okc and z or 0, ids = {} })
    return true
end

local function look()
    local okp, ped = call("PLAYER::PLAYER_PED_ID", "->h")
    local okc, cx, cy, cz = call("CAMERA::GET_FINAL_RENDERED_CAM_COORD", "->v3")
    local okr, pitch, _, heading = call("CAMERA::GET_FINAL_RENDERED_CAM_ROT", "i32->v3", 2)
    if not (okp and okc and okr) then
        say("can't read the camera")
        return
    end
    if okp then
        local okx, x, y, z = call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", ped, true)
        if okx then scan.px, scan.py, scan.pz = x, y, z end
        local oki, interior = call("INTERIOR::GET_INTERIOR_FROM_ENTITY", "h->i32", ped)
        log("interior id: " .. (oki and tostring(interior) or "err"))
    end
    -- radians; GTA style: heading 0 looks north (+y)
    local dx = -math.sin(heading) * math.cos(pitch)
    local dy = math.cos(heading) * math.cos(pitch)
    local dz = math.sin(pitch)
    local tx, ty, tz = cx + dx * LOOK_DISTANCE, cy + dy * LOOK_DISTANCE, cz + dz * LOOK_DISTANCE
    log(string.format("look from %.2f %.2f %.2f, heading %.3f pitch %.3f", cx, cy, cz, heading, pitch))
    local oks, probe = call("SHAPETEST::START_EXPENSIVE_SYNCHRONOUS_SHAPE_TEST_LOS_PROBE",
        "v3,v3,i32,h,i32->i32", cx, cy, cz, tx, ty, tz, -1, ped, 7)
    if not oks then
        say("look failed: " .. tostring(probe))
        return
    end
    local hit = buffer.create(16)
    local endp = buffer.create(16)
    local normal = buffer.create(16)
    local ent = buffer.create(16)
    local okr2, status = call("SHAPETEST::GET_SHAPE_TEST_RESULT", "i32,buf,buf,buf,buf,b->u32",
        probe, hit, endp, normal, ent, false)
    if not okr2 then
        say("look result failed: " .. tostring(status))
        return
    end
    local did_hit = buffer.readu32(hit, 0) ~= 0
    local hx, hy, hz = buffer.readf32(endp, 0), buffer.readf32(endp, 4), buffer.readf32(endp, 8)
    local nx, ny, nz = buffer.readf32(normal, 0), buffer.readf32(normal, 4), buffer.readf32(normal, 8)
    local handle = buffer.readstring(ent, 0, 16)
    log(string.format("look result: status %s hit %s at %.2f %.2f %.2f (%.1f m), facing %.2f %.2f %.2f, entity %s",
        tostring(status), tostring(did_hit), hx, hy, hz,
        math.sqrt((hx - cx) ^ 2 + (hy - cy) ^ 2 + (hz - cz) ^ 2), nx, ny, nz, hex(handle)))
    if not did_hit then
        say("the line hit nothing. Face the TV and press NUMPAD1 again")
        return
    end
    if N.handle_valid(handle) then
        local is_tv = check_entity(handle, "hit")
        rebuild_ways()
        if is_tv then
            say(string.format("found a screen! %d ways to try: press NUMPAD3", #ways))
        else
            say("hit an object with no screen. Check vise.log, or press NUMPAD5")
        end
    else
        say("hit part of the building, not an object. Press NUMPAD5 next")
    end
end

------------------------------------------------------------------------
-- Near: every object close to you (game item set)
------------------------------------------------------------------------
local NEAR_RADIUS = 8.0

local function near()
    local okp, ped = call("PLAYER::PLAYER_PED_ID", "->h")
    if not okp then
        say("can't find the player")
        return
    end
    local okx, x, y, z = call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", ped, true)
    if not okx then
        say("can't read your position")
        return
    end
    scan.px, scan.py, scan.pz = x, y, z
    local okc, set = call("ITEMSETS::CREATE_ITEMSET", "b->i32", true)
    if not okc or type(set) ~= "number" then
        say("near failed (item set): " .. tostring(set))
        return
    end
    local found, with_screen = 0, 0
    for _, kind in { 3, 0 } do
        local okn, got = call("ENTITY::_GET_ENTITIES_NEAR_POINT", "v3,f32,i32,i32->i32", x, y, z, NEAR_RADIUS, set, kind)
        local oks, size = call("ITEMSETS::GET_ITEMSET_SIZE", "i32->i32", set)
        log(string.format("near (type %d): returned %s, set size %s", kind,
            okn and tostring(got) or tostring(got), oks and tostring(size) or "err"))
        if oks and type(size) == "number" and size > 0 then
            for i = 0, math.min(size, 200) - 1 do
                local oki, item = call("ITEMSETS::GET_INDEXED_ITEM_IN_ITEMSET", "i32,i32->i32", i, set)
                if oki then
                    local okt, itype = call("MISC::_GET_ITEM_TYPE", "i32->u32", item)
                    local oko, obj = call("MISC::_GET_OBJECT_FROM_INDEXED_ITEM", "i32->h", item)
                    if oko and N.handle_valid(obj) then
                        found += 1
                        if check_entity(obj, string.format("near #%d item type %s", i, okt and tostring(itype) or "?")) then
                            with_screen += 1
                        end
                    end
                end
            end
            break
        end
    end
    call("ITEMSETS::DESTROY_ITEMSET", "i32->", set)
    rebuild_ways()
    say(string.format("near: %d objects, %d with a screen, %d ways to try (NUMPAD3)", found, with_screen, #ways))
end

------------------------------------------------------------------------
-- Drawing
------------------------------------------------------------------------
local function make_our_picture()
    if our_pic then return end
    local W, H = 128, 128
    local buf = buffer.create(W * H * 4)
    -- colour bars with a white frame: easy to recognise on a TV
    local bars = { 0xFF0000FF, 0xFF00FFFF, 0xFF00FF00, 0xFFFFFF00, 0xFFFF0000, 0xFFFF00FF, 0xFF0000FF, 0xFFFFFFFF }
    for y = 0, H - 1 do
        for x = 0, W - 1 do
            local c = bars[math.floor(x / (W / 8)) + 1]
            if x < 4 or y < 4 or x >= W - 4 or y >= H - 4 then c = 0xFFFFFFFF end
            buffer.writeu32(buf, (y * W + x) * 4, c) -- little endian: R,G,B,A bytes
        end
    end
    local key, why = vise.gameui.picture_rgba(PIC_NAME, W, H, buf)
    if type(key) == "string" then
        our_pic = key
        log("our test picture key=" .. key)
    else
        log("picture_rgba failed: " .. tostring(why))
    end
end

local function draw_full(pic: string, group: string)
    call("GRAPHICS::_DRAW_SPRITE_WITH_UV", SPRITE_SIG, pic, group,
        0.5, 0.5, 1.0, 1.0, 0.0, 255, 255, 255, 255, 0.0, 0.0, 1.0, 1.0)
end

-- Our picture is a dictionary: try it as a single picture and as dictionary + texture name.
local our_ready: boolean? = nil
local function draw_ours(cx: number, cy: number, w: number, h: number, cover: boolean)
    if not our_pic then return end
    local pic = our_pic :: string
    local hash = vise.joaat(PIC_NAME)
    if our_ready == nil then
        local okc, found = call("GRAPHICS::_IS_TEXTURE_IN_DICT", "u64,u32->b", pic, hash)
        our_ready = okc and found == true
        log("our picture in its dictionary: " .. (okc and tostring(found) or tostring(found)))
    end
    -- black over the whole screen (our picture tinted black), then the colour bars
    if cover then
        call(SCRIPT_SPRITE, SCRIPT_SPRITE_SIG, pic, hash, 0.5, 0.5, 1.0, 1.0, 0.0, 0, 0, 0, 255, 0.0, 0.0, 1.0, 1.0)
    end
    call(SCRIPT_SPRITE, SCRIPT_SPRITE_SIG, pic, hash, cx, cy, w, h, 0.0, 255, 255, 255, 255, 0.0, 0.0, 1.0, 1.0)
end

local logged_draw = false
local function screen_test_tick()
    local ready = vise.gameui.texture_set(STOCK_PIC)
    if ready then
        call("GRAPHICS::_DRAW_SPRITE_WITH_UV", SPRITE_SIG, STOCK_PIC, STOCK_PIC,
            0.30, 0.5, 0.12, 0.40, 0.0, 255, 255, 255, 255, 0.0, 0.0, 1.0, 1.0)
    end
    draw_ours(0.62, 0.5, 0.2, 0.2, false)
    if not logged_draw then
        logged_draw = true
        log("screen test: stock picture ready=" .. tostring(ready) .. ", our picture ready=" .. tostring(our_ready))
    end
end

local default_rid = 0
local own_rt: { [Screen]: number } = {}

local logged_way = 0
local function tv_tick()
    local w = ways[tv_way]
    if not w then return end
    local rid = w.id
    if rid == -1 then
        -- Our own render target, put on the TV entity like the phone does it.
        local sc = w.screen
        rid = own_rt[sc] or 0
        if rid == 0 then
            local oka, id = call("GRAPHICS::_ALLOCATE_RENDER_TARGET", "i32,i32,i32,b->i32", 512, 512, 0x1C, false)
            log("allocate render target: " .. (oka and tostring(id) or "err"))
            if not oka or type(id) ~= "number" or id <= 0 then
                tv_way = 0
                return
            end
            allocated[#allocated + 1] = id
            own_rt[sc] = id
            rid = id
            for s = 0, sc.rt_count - 1 do
                local oku, r = call("GRAPHICS::_UPDATE_RENDER_TARGET_ON_ENTITY", "h,i32,i32->i32", sc.entity, s, id)
                log(string.format("bind render target %d to slot %d: %s", id, s, oku and tostring(r) or "err"))
            end
        end
    end
    call("GRAPHICS::SET_SCRIPT_GFX_DRAW_ORDER", "i32->", 7) -- draw late
    call("HUD::SET_TEXT_RENDER_ID", "i32->", rid)
    local stock_ready = false
    draw_ours(0.5, 0.5, 0.6, 0.6, true)
    call("HUD::SET_TEXT_RENDER_ID", "i32->", default_rid)
    call("GRAPHICS::SET_SCRIPT_GFX_DRAW_ORDER", "i32->", 4)
    if logged_way ~= tv_way then
        logged_way = tv_way
        log(string.format("way %d drawing on render id %d: wallpaper ready=%s, our picture ready=%s",
            tv_way, rid, tostring(stock_ready), tostring(our_ready)))
    end
end

local function set_skip(ent: string, on: boolean)
    local ok, err = call("GRAPHICS::_SKIP_DEFAULT_RENDER_TARGET_ON_ENTITY", "h,b->", ent, on)
    log(string.format("game picture %s on %s: %s", on and "off" or "back on", hex(ent), ok and "ok" or tostring(err)))
    skipped[ent] = if on then true else nil
end

local function unskip_all()
    for ent in skipped do
        set_skip(ent, false)
    end
    for ent, how in sound_changed do
        if how == "volume" then
            local ok, r = call("AUDIO::_SET_ENTITY_RADIO_VOLUME", "h,f32,b->b", ent, 1.0, false)
            log("TV sound back to 1: " .. tostring(r) .. (ok and "" or " (call failed)"))
        else
            local ok, r = call("AUDIO::_TURN_ENTITY_RADIO_ON", "h,b->b", ent, false)
            log("TV sound back on: " .. tostring(r) .. (ok and "" or " (call failed)"))
        end
    end
    sound_changed = {}
end

local function next_way()
    if #ways == 0 then
        say("nothing found yet: face the TV and press NUMPAD1")
        return
    end
    tv_way += 1
    if tv_way > #ways then
        tv_way = 1
    end
    make_our_picture()
    unskip_all()
    local w = ways[tv_way]
    if w.skip and w.screen.entity then
        set_skip(w.screen.entity :: string, true)
    end
    if w.screen.entity then
        local ent = w.screen.entity :: string
        local oki, on = call("AUDIO::_GET_ENTITY_RADIO_IS_ON", "h,b->b", ent, false)
        log("TV sound is on: " .. tostring(on) .. (oki and "" or " (call failed)"))
        if w.mode == "quiet" then
            local ok, r = call("AUDIO::_SET_ENTITY_RADIO_VOLUME", "h,f32,b->b", ent, 0.0, false)
            log("TV sound to 0: " .. tostring(r) .. (ok and "" or " (call failed)"))
            sound_changed[ent] = "volume"
        elseif w.mode == "off" then
            local ok, r = call("AUDIO::_TURN_ENTITY_RADIO_OFF", "h,b->b", ent, false)
            log("TV sound off: " .. tostring(r) .. (ok and "" or " (call failed)"))
            sound_changed[ent] = "off"
        end
    end
    say(string.format("way %d of %d: %s (id %d). Look at the TV!", tv_way, #ways, w.label, w.id))
end

local function stop_all()
    if chan.on then chan_off(true) elseif chan.rt ~= 0 and chan.free_at == 0 then chan.free_at = clock_ms + 1000 end
    tv_way = 0
    show.on = false
    show.own = 0
    unskip_all()
    screen_test = false
    for _, id in allocated do
        call("GRAPHICS::_DEALLOCATE_RENDER_TARGET", "i32->", id)
    end
    allocated = {}
    own_rt = {}
    for _, p in pins do
        call("ENTITY::_UNPIN_MAP_ENTITY", "i32->", p)
    end
    pins = {}
    for _, p in pending do
        call("ENTITY::_UNPIN_MAP_ENTITY", "i32->", p.pin)
    end
    pending = {}
    scan.active = false
    vise.gameui.texture_set_release(STOCK_PIC)
    if our_pic then
        vise.gameui.picture_release(our_pic :: string)
        our_pic = nil
        our_ready = nil
    end
    if chan.card then
        vise.gameui.picture_release(chan.card :: string)
        chan.card = nil
        card_row = 0
    end
    say("stopped and cleaned up")
end


------------------------------------------------------------------------
-- Auto test: NUMPAD3 runs every try on its own, 4 s each
------------------------------------------------------------------------
type Try = { skip: boolean, target: string, draw: string, order: number, keep: boolean? }
-- v0.7 showed: our own render target bound to the TV makes it black (try 8).
-- Now: get our drawing INTO that render target.
local TRIES: { Try } = {
    { skip = false, target = "own", draw = "ours", order = 7 },              -- 1 like try 8 before
    { skip = false, target = "own_q", draw = "ours", order = 7 },            -- 2 the TV's render id after binding
    { skip = false, target = "own_q", draw = "wall", order = 7 },            -- 3 same, game wallpaper
    { skip = false, target = "own", draw = "wall", order = 7 },              -- 4 our id, game wallpaper
    { skip = false, target = "own", draw = "ours", order = 7, keep = true }, -- 5 render id left on for the frame
    { skip = false, target = "own_q", draw = "ours", order = 7, keep = true }, -- 6 same, TV's id
    { skip = false, target = "own", draw = "ours", order = 0 },              -- 7 earliest draw order
    { skip = false, target = "own", draw = "both", order = 4 },              -- 8 both pictures, normal order
}
local TRY_MS = 4000

local function show_ent(): string?
    for _, sc in screens do
        if sc.entity then return sc.entity end
    end
    return nil
end

local function show_rid(): number
    for _, sc in screens do
        for _, id in sc.ids do
            return id
        end
    end
    return 0
end

local function show_begin_try()
    local t = TRIES[show.i]
    local ent = show_ent() :: string
    unskip_all()
    if t.skip then set_skip(ent, true) end
    if t.target ~= "tv" and show.own == 0 then
        local oka, id = call("GRAPHICS::_ALLOCATE_RENDER_TARGET", "i32,i32,i32,b->i32", 512, 512, 0x1C, false)
        log("allocate render target: " .. (oka and tostring(id) or "err"))
        if oka and type(id) == "number" and id > 0 then
            show.own = id
            allocated[#allocated + 1] = id
            local oku, r = call("GRAPHICS::_UPDATE_RENDER_TARGET_ON_ENTITY", "h,i32,i32->i32", ent, 0, id)
            log("bind our render target to the TV: " .. (oku and tostring(r) or "err"))
            local okq, q = call("HUD::_GET_ENTITY_RENDER_TARGET_ID", "h,i32->i32", ent, 0)
            log("TV render id after binding: " .. (okq and tostring(q) or "err"))
            if okq and type(q) == "number" and q > 0 then show.own_q = q end
        end
    end
    log(string.format("try %d: game picture %s, draw %s on %s, order %d", show.i,
        t.skip and "off" or "on", t.draw, t.target, t.order))
    pcall(vise.subtitle.show, string.format("ViceTube try %d of %d", show.i, #TRIES), TRY_MS - 200)
end

local function show_start()
    if show_ent() == nil or show_rid() <= 0 then
        say("face the TV and press NUMPAD1 first")
        return
    end
    tv_way = 0
    make_our_picture()
    show.on, show.i, show.started = true, 1, clock_ms
    show_begin_try()
end

local function show_end()
    show.on = false
    unskip_all()
    local ent = show_ent()
    if show.own ~= 0 and ent then
        call("GRAPHICS::_REMOVE_PER_ENTITY_RENDER_TARGET", "h->", ent)
    end
    for _, id in allocated do
        call("GRAPHICS::_DEALLOCATE_RENDER_TARGET", "i32->", id)
    end
    allocated = {}
    show.own = 0
    show.own_q = 0
    call("HUD::SET_TEXT_RENDER_ID", "i32->", default_rid)
    call("GRAPHICS::SET_SCRIPT_GFX_DRAW_ORDER", "i32->", 4)
    say("tries done. Tell Claude which try numbers looked different")
end

local function show_tick()
    local now = clock_ms
    if now - show.started >= TRY_MS then
        show.i += 1
        show.started = now
        if show.i > #TRIES then
            show_end()
            return
        end
        show_begin_try()
    end
    local t = TRIES[show.i]
    if t.draw == "none" then return end
    local rid = if t.target == "own" then show.own elseif t.target == "own_q" then show.own_q else show_rid()
    if rid <= 0 then return end
    call("GRAPHICS::SET_SCRIPT_GFX_DRAW_ORDER", "i32->", t.order)
    call("HUD::SET_TEXT_RENDER_ID", "i32->", rid)
    if t.draw == "ours" or t.draw == "both" then
        draw_ours(0.5, 0.5, 1.0, 1.0, false)
    end
    if t.draw == "wall" or t.draw == "both" then
        if vise.gameui.texture_set(STOCK_PIC) then
            draw_full(STOCK_PIC, STOCK_PIC)
        end
    end
    if not t.keep then
        call("HUD::SET_TEXT_RENDER_ID", "i32->", default_rid)
        call("GRAPHICS::SET_SCRIPT_GFX_DRAW_ORDER", "i32->", 4)
    end
end


------------------------------------------------------------------------
-- ViceTube channel: NUMPAD3 switches the TV to our own screen and back
-- (the try-8 way: our render target on the TV, drawn at draw order 4)
------------------------------------------------------------------------

-- Built a few rows per tick (a script may only do so much work in one tick).
local function card_step()
    if chan.card or card_row >= CARD_H then return end
    if card_buf == nil then card_buf = buffer.create(CARD_W * CARD_H * 4) end
    local buf = card_buf :: buffer
    local cx, cy = CARD_W / 2, CARD_H / 2
    local last = math.min(card_row + 8, CARD_H) - 1
    for y = card_row, last do
        local by = math.abs(y - cy)
        for x = 0, CARD_W - 1 do
            local r, g, b
            -- dark background with a soft glow in the middle
            local d = math.sqrt((x - cx) ^ 2 + (y - cy) ^ 2) / CARD_W
            local v = math.floor(30 - 22 * math.min(d * 2, 1))
            r, g, b = v, v, v
            -- red rounded play button, 80 x 56, with a white triangle
            local bx = math.abs(x - cx)
            if bx <= 40 and by <= 28 then
                local inside = true
                if bx > 28 and by > 16 then
                    inside = (bx - 28) ^ 2 + (by - 16) ^ 2 <= 144
                end
                if inside then
                    r, g, b = 230, 30, 40
                    local tx = x - (cx - 10)
                    if tx >= 0 and tx <= 24 and by <= 14 - tx * 14 / 24 then
                        r, g, b = 255, 255, 255
                    end
                end
            end
            -- thin progress bar near the bottom
            if y >= CARD_H - 14 and y <= CARD_H - 12 and x >= 16 and x <= CARD_W - 16 then
                if x <= 16 + (CARD_W - 32) * 0.3 then r, g, b = 230, 30, 40 else r, g, b = 90, 90, 90 end
            end
            buffer.writeu32(buf, (y * CARD_W + x) * 4, 0xFF000000 + b * 0x10000 + g * 0x100 + r)
        end
    end
    card_row = last + 1
    if card_row >= CARD_H then
        local key, why = vise.gameui.picture_rgba(CARD_NAME, CARD_W, CARD_H, buf)
        if type(key) == "string" then
            chan.card = key
            log("channel card key=" .. key)
        else
            log("channel card failed: " .. tostring(why))
        end
        card_buf = nil
    end
end

-- The game's TV plays a Bink movie (picture + sound). Pause every loaded one while
-- the ViceTube channel is on, and play them again after.
local function pause_binks()
    paused_binks = {}
    local found = {}
    for id = 0, 255 do
        local ok, st = call("GRAPHICS::_GET_BINK_MOVIE_LOAD_STATE", "i32->i32", id)
        if ok and type(st) == "number" and st ~= 0 then
            found[#found + 1] = string.format("%d=%d", id, st)
            local okp = call("GRAPHICS::_PAUSE_BINK_MOVIE", "i32->", id)
            if okp then paused_binks[#paused_binks + 1] = id end
        end
    end
    log("channel: game movies found (id=state): " .. (if #found > 0 then table.concat(found, " ") else "none")
        .. ", paused " .. #paused_binks)
end

local function resume_binks()
    for _, id in paused_binks do
        call("GRAPHICS::PLAY_BINK_MOVIE", "i32->", id)
    end
    if #paused_binks > 0 then log("channel: game movies playing again: " .. #paused_binks) end
    paused_binks = {}
end

-- The room: pause with the game, sound from the TV, brightness
local room = { frame = -1, same = 0, paused = false, next_space = 0.0, bright = 0.35 }

local function room_send_look()
    pcall(vise.events.emit, "vicetube.look", { bright = room.bright })
end

local function room_tick()
    if not chan.on then
        room.paused = false
        return
    end
    -- the game's pause menu (and map) stops the frame counter, scripts keep running
    local now = vise.perf.now_ms()
    local okf, fc = call("MISC::GET_FRAME_COUNT", "->i32")
    if okf and type(fc) == "number" then
        if fc ~= room.frame then
            room.frame, room.same = fc, 0
            if room.paused then
                room.paused = false
                if not chan.user_paused and chan.tuned then pcall(vise.events.emit, "vicetube.resume", nil) end
                log("channel: game running again, video goes on")
            end
        else
            room.same += 1 -- the same frame for many script ticks in a row = paused
        end
        if not room.paused and room.same >= 8 then
            room.paused = true
            pcall(vise.events.emit, "vicetube.pause", nil)
            log("channel: game paused, video paused")
        end
    end
    if room.paused or now < room.next_space or chan.tv == nil then return end
    room.next_space = now + 100
    if #chan.tvs > 1 and now >= chan.next_pick then
        -- the sound comes from the TV in your room (else the nearest)
        chan.next_pick = now + 1000
        local okp, ped = call("PLAYER::PLAYER_PED_ID", "->h")
        local okx, px, py, pz = call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", ped, true)
        local okk, my_key = call("INTERIOR::GET_ROOM_KEY_FROM_ENTITY", "h->u32", ped)
        if okp and okx then
            local best, best_score = chan.tv, math.huge
            for _, tv in ipairs(chan.tvs) do
                local okc, x, y, z = call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", tv, false)
                local okk2, key = call("INTERIOR::GET_ROOM_KEY_FROM_ENTITY", "h->u32", tv)
                if okc then
                    local d = math.sqrt((x - px) ^ 2 + (y - py) ^ 2 + (z - pz) ^ 2)
                    local score = d + (if okk and okk2 and my_key ~= 0 and key == my_key then 0 else 100)
                    if score < best_score then best, best_score = tv, score end
                end
            end
            if best ~= chan.tv then
                chan.tv = best
                log("channel: sound now from TV " .. hex(best :: string))
            end
        end
    end
    -- where the TV is from the camera
    local okc, cx, cy, cz = call("CAMERA::GET_FINAL_RENDERED_CAM_COORD", "->v3")
    local okr, _, _, heading = call("CAMERA::GET_FINAL_RENDERED_CAM_ROT", "i32->v3", 2)
    local okt, tx, ty, tz = call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", chan.tv, false)
    if not (okc and okr and okt and type(cx) == "number" and type(tx) == "number" and type(heading) == "number") then return end
    local dx, dy, dz = tx - cx, ty - cy, (tz + 0.4) - cz
    local d = math.sqrt(dx * dx + dy * dy + dz * dz)
    -- heading 0 faces +Y, pi/2 faces -X (radians)
    local fx, fy = -math.sin(heading), math.cos(heading)
    local rx, ry = math.cos(heading), math.sin(heading)
    local flat = math.max(math.sqrt(dx * dx + dy * dy), 0.001)
    local pan = (dx * rx + dy * ry) / flat
    local front = (dx * fx + dy * fy) / flat
    -- the TV buttons (D-pad) only work when you're by the TV
    do
        local okq, pq = call("PLAYER::PLAYER_PED_ID", "->h")
        local okw, wx, wy, wz = call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", pq, true)
        if okq and okw and type(wx) == "number" then
            chan.near = math.sqrt((tx - wx) ^ 2 + (ty - wy) ^ 2 + (tz - wz) ^ 2) <= 5.0
        end
    end
    local gain = if d <= 2.5 then 1.0 else 2.5 / d
    if d > 35 then gain = 0 end
    local dull = math.clamp((d - 3) / 15, 0, 1)
    if front < 0 then dull = math.min(1, dull + 0.2 * -front) end
    -- in another room (or outside): much quieter and muffled
    local okp, pin = false, nil
    local okpp, ped = call("PLAYER::PLAYER_PED_ID", "->h")
    if okpp and ped ~= nil then okp, pin = call("INTERIOR::GET_INTERIOR_FROM_ENTITY", "h->i32", ped) end
    local oktv, tvin = call("INTERIOR::GET_INTERIOR_FROM_ENTITY", "h->i32", chan.tv)
    if okp and oktv and type(pin) == "number" and type(tvin) == "number" and tvin ~= 0 and pin ~= tvin then
        gain *= 0.2
        dull = math.max(dull, 0.85)
    end
    pcall(vise.events.emit, "vicetube.space", { gain = gain, pan = pan, dull = dull })
end

local TEST_URL = "https://www.youtube.com/watch?v=aqz-KE-bpKQ" -- Big Buck Bunny (Blender, free film)

-- The game handed the phone and the TV the same screen id (32767). Try other
-- ways to ask for a screen and keep the first one that is different.
local ALLOC_TRIES = {
    { 512, 512, 0x1C, true }, { 432, 768, 0x1C, true }, { 256, 256, 0x1C, false },
    { 1024, 512, 0x1C, false }, { 512, 1024, 0x1C, true }, { 256, 512, 0x1C, true },
    { 128, 128, 0x1C, false }, { 640, 360, 0x1C, false },
}
local function second_screen(other: number, who: string): number
    for i, a in ipairs(ALLOC_TRIES) do
        local ok, id = call("GRAPHICS::_ALLOCATE_RENDER_TARGET", "i32,i32,i32,b->i32", a[1], a[2], a[3], a[4])
        log(string.format("%s: screen try %d (%dx%d, %s): %s", who, i, a[1], a[2], tostring(a[4]), tostring(ok and id)))
        -- 35 is the id the phone and TVs already draw their own pictures with: not a new screen
        if ok and type(id) == "number" and id > 0 and id ~= other and id ~= 35 then return id end
    end
    return 0
end

local glass_own: () -> number = function() return 0 end
-- set by the phone app: called when the TV gets a screen id (the game can hand out the same one twice)
local glass_clash: ((id: number) -> ())? = nil

-- One line test from a to b; the object it hits (or nil).
local function probe_entity(ax: number, ay: number, az: number, bx: number, by: number, bz: number): string?
    local okp, ped = call("PLAYER::PLAYER_PED_ID", "->h")
    local oks, probe = call("SHAPETEST::START_EXPENSIVE_SYNCHRONOUS_SHAPE_TEST_LOS_PROBE",
        "v3,v3,i32,h,i32->i32", ax, ay, az, bx, by, bz, -1, if okp then ped else nil, 7)
    if not oks then return nil end
    local hit, endp, normal, ent = buffer.create(16), buffer.create(16), buffer.create(16), buffer.create(16)
    local okr = call("SHAPETEST::GET_SHAPE_TEST_RESULT", "i32,buf,buf,buf,buf,b->u32", probe, hit, endp, normal, ent, false)
    if not okr or buffer.readu32(hit, 0) == 0 then return nil end
    local h = buffer.readstring(ent, 0, 16)
    return if N.handle_valid(h) then h else nil
end

-- Finds the TV without having to face it: the nearest screen of a known TV
-- model in the same room (interior) as you, within 12 m.
local function find_tv(): (string?, { string })
    local all: { string } = {}
    local okp, ped = call("PLAYER::PLAYER_PED_ID", "->h")
    if not okp then return nil, all end
    local okx, px, py, pz = call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", ped, true)
    if not okx then return nil, all end
    scan.px, scan.py, scan.pz = px, py, pz
    local oki, my_room = call("INTERIOR::GET_INTERIOR_FROM_ENTITY", "h->i32", ped)
    for _, m in ipairs(KNOWN_TVS) do
        local oko, obj = call("OBJECT::GET_CLOSEST_OBJECT_OF_TYPE", "v3,f32,u64,b,b->h", px, py, pz, TV_FIND_RADIUS, m, false, false)
        if oko and N.handle_valid(obj) then check_entity(obj, "nearby TV") end
    end
    -- known TV spots: short lines aimed at the spot from around it (no need to face it)
    for _, sp in ipairs(TV_SPOTS) do
        local d = math.sqrt((sp[1] - px) ^ 2 + (sp[2] - py) ^ 2 + (sp[3] - pz) ^ 2)
        if d < TV_FIND_RADIUS then
            local have = false
            for _, sc in screens do
                if sc.entity and N.handle_valid(sc.entity) and math.abs(sc.x - sp[1]) < 0.5 and math.abs(sc.y - sp[2]) < 0.5 then
                    have = true
                end
            end
            for k = 0, 7 do
                if have then break end
                local a = k * math.pi / 4
                local e = probe_entity(sp[1] + math.cos(a) * 0.9, sp[2] + math.sin(a) * 0.9, sp[3], sp[1], sp[2], sp[3])
                if e ~= nil and check_entity(e, "TV spot") then have = true end
            end
        end
    end
    -- apartments can have two TVs (bedroom + living room): the one in your room wins, then the nearest
    local okk, my_key = call("INTERIOR::GET_ROOM_KEY_FROM_ENTITY", "h->u32", ped)
    local best: string? = nil
    local best_score = math.huge
    local best_d, best_same = 0, false
    for _, sc in screens do
        local e = sc.entity
        if e and N.handle_valid(e) then
            local okc, x, y, z = call("ENTITY::GET_ENTITY_COORDS", "h,b->v3", e, false)
            if okc then
                local d = math.sqrt((x - px) ^ 2 + (y - py) ^ 2 + (z - pz) ^ 2)
                local okr, inter = call("INTERIOR::GET_INTERIOR_FROM_ENTITY", "h->i32", e)
                local same_place = not (oki and okr) or inter == my_room
                local okk2, key = call("INTERIOR::GET_ROOM_KEY_FROM_ENTITY", "h->u32", e)
                local same_room = okk and okk2 and my_key ~= 0 and key == my_key
                local score = d + (if same_room then 0 else 100)
                if d < TV_FIND_RADIUS and same_place and not table.find(all, e) then table.insert(all, e) end
                if d < TV_FIND_RADIUS and same_place and score < best_score then
                    best, best_score, best_d, best_same = e, score, d, same_room == true
                end
            end
        end
    end
    if best ~= nil then
        log(string.format("channel: found the TV by itself, %.1f m away%s; %d TV(s) in this home", best_d,
            if best_same then ", same room" else "", #all))
    end
    return best, all
end

-- How many channels the game's TV has (Moose counted): Y apartments 4, most places 3.
local TV_CHANNELS: { [string]: number } = {
    ["0x2EDB4C399C8BFAD6"] = 4,
    ["0xD7D2BDD6378113FE"] = 4,
}
local function tv_channels(tv: string): number
    local ok, m = call("ENTITY::GET_ENTITY_MODEL", "h->u64", tv)
    local n = if ok then TV_CHANNELS[string.upper(string.gsub(tostring(m), "^0x", ""))] else nil
    if n == nil and ok then n = TV_CHANNELS["0x" .. string.upper(string.gsub(tostring(m), "^0[xX]", ""))] end
    log("channel: this TV has " .. tostring(n or 3) .. " game channels (model " .. tostring(m) .. ")")
    return n or 3
end

local function chan_on(src: any)
    local ent, _all = find_tv()
    local all: { string } = if ent then { ent :: string } else {} -- one TV: the one in your room
    if ent == nil then
        local before = #screens
        look() -- last try: the TV in front of you
        if #screens > before then ent = screens[#screens].entity end
        all = if ent then { ent :: string } else {}
    end
    if ent == nil then
        say("can't find a TV in this room. Look at the TV once and try again (I'll remember it)")
        return
    end
    unskip_all()
    if chan.rt == 0 then
        local oka, id = call("GRAPHICS::_ALLOCATE_RENDER_TARGET", "i32,i32,i32,b->i32", 512, 512, 0x1C, false)
        log("channel: allocate render target: " .. (oka and tostring(id) or "err"))
        if not (oka and type(id) == "number" and id > 0) then
            say("could not make a TV screen")
            return
        end
        chan.rt = id
        if glass_clash ~= nil then glass_clash(id) end
    end
    -- every TV in the home shows the same picture (one screen of ours, bound to each)
    for _, tv in ipairs(all) do
        local oku, r = call("GRAPHICS::_UPDATE_RENDER_TARGET_ON_ENTITY", "h,i32,i32->i32", tv, 0, chan.rt)
        log("channel: bind to TV " .. hex(tv) .. ": " .. (oku and tostring(r) or "err"))
    end
    chan.tvs = all
    chan.tv = ent
    chan.on = true
    chan.tuned = true
    chan.flip = 0
    chan.pos, chan.entry = 0, "right" -- ViceTube sits just before the channel you were watching
    chan.nch = tv_channels(ent :: string)
    pause_binks()
    video.state = "asked"
    local oke, err = pcall(vise.events.emit, "vicetube.play", src)
    log("channel: asked the video plugin to play: " .. (oke and "ok" or tostring(err)))
    chan.free_at = 0
    chan.logged = false
    room_send_look()
    say("ViceTube channel ON. NUMPAD3 again = normal TV. NUMPAD + / - = brightness")
end

-- The game gives us one screen. While the phone app is open it has it, and the
-- TVs get it back when the app closes (the video and sound keep going).
local function chan_lend(on: boolean)
    if chan.lent == on then return end
    chan.lent = on
    for _, tv in ipairs(chan.tvs) do
        if on or chan.tuned then
            call("GRAPHICS::_UPDATE_RENDER_TARGET_ON_ENTITY", "h,i32,i32->i32", tv, 0, if on then -1 else chan.rt)
        end
    end
    chan.tv_live = {}
    log(if on then "channel: lent the screen to the phone app" else "channel: the TVs have the screen again")
end

local function chan_off(free: boolean)
    local tvs = chan.tvs
    if #tvs == 0 and chan.tv then tvs = { chan.tv :: string } end
    for _, tv in ipairs(tvs) do
        -- the phone's own code gives its screen back by writing -1
        local oku, r = call("GRAPHICS::_UPDATE_RENDER_TARGET_ON_ENTITY", "h,i32,i32->i32", tv, 0, -1)
        log("channel: unbind from TV: " .. (oku and tostring(r) or "err"))
        local okr, err = call("GRAPHICS::_REMOVE_PER_ENTITY_RENDER_TARGET", "h->", tv)
        log("channel: give the TV its own screen back: " .. (okr and "ok" or tostring(err)))
    end
    chan.on = false
    chan.lent = false
    chan.tv_live = {}
    chan.tv = nil
    chan.tvs = {}
    resume_binks()
    pcall(vise.events.emit, "vicetube.stop", nil)
    video.state = "none"
    if chan.rt ~= 0 then
        chan.free_at = clock_ms + 1000 -- free our screen a second later, once the TV let go of it
    end
end

-- ViceTube is its own channel on the TV. Flip away (D-pad left/right) = the game's
-- channels come back and our video waits (paused); flip back = ViceTube again.
local function chan_tune(on: boolean)
    if not chan.on or chan.tuned == on then return end
    chan.tuned = on
    chan.flip = 0
    chan.tv_live = {}
    if on then
        if not chan.lent then
            for _, tv in ipairs(chan.tvs) do
                call("GRAPHICS::_UPDATE_RENDER_TARGET_ON_ENTITY", "h,i32,i32->i32", tv, 0, chan.rt)
            end
        end
        pause_binks()
        if not chan.user_paused then pcall(vise.events.emit, "vicetube.resume", nil) end
        chan.logged = false
        log("channel: back on the ViceTube channel")
        pcall(vise.subtitle.show, "ViceTube channel", 2000)
    else
        for _, tv in ipairs(chan.tvs) do
            call("GRAPHICS::_UPDATE_RENDER_TARGET_ON_ENTITY", "h,i32,i32->i32", tv, 0, -1)
            call("GRAPHICS::_REMOVE_PER_ENTITY_RENDER_TARGET", "h->", tv)
        end
        resume_binks()
        pcall(vise.events.emit, "vicetube.pause", nil)
        log("channel: flipped to the game's TV channels, ViceTube video waits")
        pcall(vise.subtitle.show, "Game TV. Flip back the other way for ViceTube", 3000)
    end
end

-- Learning the game's channels: which Bink movies are loaded/playing after a flip
local function snap_tick()
    if chan.snap_at == 0 or clock_ms < chan.snap_at then return end
    chan.snap_at = 0
    local found = {}
    for id = 0, 15 do
        local ok, st = call("GRAPHICS::_GET_BINK_MOVIE_LOAD_STATE", "i32->i32", id)
        if ok and type(st) == "number" and st ~= 0 then found[#found + 1] = string.format("%d=%d", id, st) end
    end
    log("tv: after flip " .. chan.snap_dir .. (if chan.tuned then " (ViceTube)" else "") .. ": movies " .. table.concat(found, " "))
end

local function chan_tick()
    card_step()
    snap_tick()
    if chan.free_at > 0 and clock_ms >= chan.free_at and not chan.on then
        if chan.rt == glass_own() then
            log("channel: kept screen " .. chan.rt .. " (the phone app uses it)")
        else
            call("GRAPHICS::_DEALLOCATE_RENDER_TARGET", "i32->", chan.rt)
            log("channel: freed our screen " .. chan.rt)
        end
        chan.rt, chan.free_at = 0, 0
    end
    if chan.on and chan.tuned and not chan.lent and clock_ms >= chan.next_check then
        -- a TV's screen only exists while that TV is on: (re)attach ours when one comes on
        chan.next_check = clock_ms + 1500
        for _, tv in ipairs(chan.tvs) do
            local okr, ready = call("ENTITY::_ENTITY_IS_RENDER_TARGET_OF_TYPE_READY", "h,i32->b", tv, 0)
            local live = okr and ready == true
            if live and not chan.tv_live[tv] then
                call("GRAPHICS::_UPDATE_RENDER_TARGET_ON_ENTITY", "h,i32,i32->i32", tv, 0, chan.rt)
                log("channel: TV " .. hex(tv) .. " is on, showing ViceTube on it")
            end
            chan.tv_live[tv] = live
        end
    end
    if not chan.on or not chan.tuned or chan.card == nil or chan.lent then return end
    local key = chan.card :: string
    call("GRAPHICS::SET_SCRIPT_GFX_DRAW_ORDER", "i32->", 4)
    call("HUD::SET_TEXT_RENDER_ID", "i32->", chan.rt)
    if video.state == "playing" then
        call(SCRIPT_SPRITE, SCRIPT_SPRITE_SIG, FRAME_KEY, vise.joaat(FRAME_NAME), 0.5, 0.5, 1.0, 1.0, 0.0,
            255, 255, 255, 255, 0.0, 0.0, 1.0, 1.0)
    else
        call(SCRIPT_SPRITE, SCRIPT_SPRITE_SIG, key, vise.joaat(CARD_NAME), 0.5, 0.5, 1.0, 1.0, 0.0,
            255, 255, 255, 255, 0.0, 0.0, 1.0, 1.0)
    end
    call("HUD::SET_TEXT_RENDER_ID", "i32->", default_rid)
    if not chan.logged then
        chan.logged = true
        log("channel: drawing the ViceTube card on screen " .. chan.rt)
    end
end

pcall(vise.events.on, "vicetube.video", function(payload: any)
    local st, why = "?", ""
    if type(payload) == "table" then
        st = tostring(payload.state)
        why = if payload.why then tostring(payload.why) else ""
    elseif type(payload) == "string" then
        st = string.match(payload, '"state":"(%w+)"') or "?"
        why = string.match(payload, '"why":"([^"]*)"') or ""
    end
    if st == "playing" then
        if chan.on then video.state = "playing" end
    elseif st == "ended" or st == "error" or st == "stopped" then
        video.state = "none"
    end
    log("video plugin says: " .. st .. (if why ~= "" then " (" .. why .. ")" else ""))
    if st == "error" then
        say("video problem: " .. why)
    elseif st == "loading" and chan.on then
        say("ViceTube: loading the video...")
    elseif st == "playing" and chan.on then
        say("ViceTube: playing")
    elseif st == "ended" and chan.on then
        say("ViceTube: video ended")
    end
end)

------------------------------------------------------------------------
-- ViceTube phone app: a tile on the phone, YouTube search, Cast to TV
------------------------------------------------------------------------
-- true once Moose allows scripts\vicetube_cache (thumbnails + fonts)
local CACHE_OK = true

local HOME_Q = "trending videos today"
local TOPICS = { "Search", "Music", "Gaming", "Comedy", "News", "Sports" }
local TOPIC_Q: { [string]: string } = {
    Music = "new music videos",
    Gaming = "gaming highlights",
    Comedy = "funny videos",
    News = "news today",
    Sports = "sports highlights",
}
local ICON_NAME = "vicetube_icon"
local ICON_S = 64

local function I_pressed(k: string): boolean
    local ok, r = pcall(vise.input.just_pressed, k)
    return ok and r == true
end

local app = {
    tile = nil :: number?,
    icon = nil :: string?,
    icon_row = 0,
    icon_buf = nil :: buffer?,
    tile_tries = 0,
    open = false,
    via_tile = false,
    closed_for = 0.0,
    screen = "list", -- "list" | "video"
    chip = 1,
    row = 0, -- 0 = the chips, 1.. = videos
    scroll = 0,
    items = {} :: { any },
    title = "Home",
    loading = false,
    why = "",
    pick = nil :: any,
    vbtn = 1,
    thumbs = {} :: { [string]: boolean },
    fonts_ready = false,
    font = nil :: number?,
    bold = nil :: number?,
    small = nil :: number?,
    font_px = 0,
    now = nil :: any,
    kb_open = false,
    kb_linger = 0,
    prev = {} :: { [string]: boolean },
    last_act = "",
    last_act_at = 0.0,
    said = {} :: { [string]: boolean },
    padq = {} :: { string },
    pad_watch = false,
    tv_said = {} :: { [string]: boolean },
    remote_url = "",
    qr = nil :: any, -- picture of the queue page address (scan with your phone)
    pad_held = 0,
    pad_seen = false,
    focus_slot = nil :: number?,
    focus_said = 0,
    status = "",
    status_until = 0.0,
    prepared = false,
}

local function app_status(msg: string)
    app.status = msg
    app.status_until = clock_ms + 5000
end

-- the chips across the top: playback controls while casting, then topics
local function chips(): { string }
    local list = {}
    if chan.on and app.now ~= nil then
        table.insert(list, if chan.user_paused then "Play" else "Pause")
        table.insert(list, "Stop")
    end
    for _, t in ipairs(TOPICS) do
        table.insert(list, t)
    end
    return list
end

-- The phone tile's icon: a round red badge with a white play triangle
-- (round like the game's own tiles; the edge is smoothed)
local function icon_step()
    if app.icon ~= nil or app.icon_row >= ICON_S then return end
    if app.icon_buf == nil then app.icon_buf = buffer.create(ICON_S * ICON_S * 4) end
    local buf = app.icon_buf :: buffer
    local c = (ICON_S - 1) / 2
    local rad = ICON_S / 2 - 1
    local last = math.min(app.icon_row + 16, ICON_S) - 1
    for y = app.icon_row, last do
        for x = 0, ICON_S - 1 do
            local r, g, b, a = 0, 0, 0, 0
            local dx, dy = x - c, y - c
            local d = math.sqrt(dx * dx + dy * dy)
            local cover = math.clamp(rad - d + 0.5, 0, 1)
            if cover > 0 then
                r, g, b = 235, 30, 40
                a = math.floor(255 * cover + 0.5)
                -- triangle pointing right, a little right of centre
                local tx = x - (c - 8)
                if tx >= 0 and tx <= 22 and math.abs(dy) <= 13 - tx * 13 / 22 then
                    r, g, b = 255, 255, 255
                end
            end
            buffer.writeu32(buf, (y * ICON_S + x) * 4, bit32.bor(r, bit32.lshift(g, 8), bit32.lshift(b, 16), bit32.lshift(a, 24)))
        end
    end
    app.icon_row = last + 1
    if app.icon_row >= ICON_S then
        local ok, key = pcall(vise.gameui.picture_rgba, ICON_NAME, ICON_S, ICON_S, buf)
        if ok and type(key) == "string" then
            app.icon = key
        else
            log("app: icon failed: " .. tostring(key))
            app.icon = ""
        end
    end
end

local function tile_step()
    if app.tile ~= nil or app.icon == nil or app.tile_tries >= 3 then return end
    if type(vise.gameui) ~= "table" or type(vise.gameui.phone) ~= "table" then return end
    app.tile_tries += 1
    local key: any = if app.icon ~= "" then app.icon else nil
    local ok, id, why = pcall(vise.gameui.phone.app_add, "vicetube", "ViceTube", key)
    if ok and type(id) == "number" then
        app.tile = id
        log("app: phone tile added, id " .. tostring(id) .. (if why then " (" .. tostring(why) .. ")" else ""))
    else
        log("app: phone tile failed: " .. tostring(id) .. " " .. tostring(why))
    end
end

local function app_search(q: string, title: string)
    app.items = {}
    app.loading = true
    app.why = ""
    app.title = title
    app.row = 0
    app.scroll = 0
    app.screen = "list"
    local ok, err = pcall(vise.events.emit, "vicetube.search", { q = q, thumbs = CACHE_OK })
    if not ok then
        app.loading = false
        app.why = "search failed: " .. tostring(err)
    end
    log("app: search for " .. title)
end

local function app_open(via_tile: boolean)
    app.open = true
    app.via_tile = via_tile
    app.closed_for = 0
    app.screen = "list"
    pcall(vise.gameui.phone.overlay_set, 0x56544245, true, "ViceTube")
    if #app.items == 0 and not app.loading then app_search(HOME_Q, "Home") end
    app.padq = {}
    app.focus_slot = nil
    if not app.said["padinfo"] then
        app.said["padinfo"] = true
        local function q(f: any): string
            local ok, v = pcall(f)
            return tostring(if ok then v else "?")
        end
        log("app: VISE pad: backend " .. q(vise.input.pad_backend) .. ", type " .. q(vise.input.pad_type)
            .. ", connected " .. q(vise.input.pad_connected))
    end
    if not app.said["homeapps"] then
        -- which stock apps sit under ours (to pick a harmless one to borrow next)
        local ok, rows = pcall(vise.gameui.phone.home_apps)
        if ok and type(rows) == "table" then
            app.said["homeapps"] = true
            for _, r in ipairs(rows) do
                log(string.format("app: phone tile slot %s id %s tile %s label 0x%08X %s%s%s", tostring(r.slot), tostring(r.id),
                    tostring(r.tile_id), tonumber(r.label_hash) or 0, tostring(r.display_name or "?"),
                    if r.custom then " (mod)" else "", if r.locked then " (locked)" else ""))
            end
        else
            log("app: phone tiles unreadable: " .. tostring(rows))
        end
    end
    log("app: opened" .. (if via_tile then " from the phone" else " with NUMPAD8"))
end

local function app_close()
    app.open = false
    pcall(vise.gameui.phone.overlay_set, 0x56544245, false)
    app.padq = {}
    log("app: closed")
end

local function cast(item: any)
    app.now = item
    local url = "https://www.youtube.com/watch?v=" .. tostring(item.id)
    chan.user_paused = false
    if chan.on then
        video.state = "asked"
        if not chan.tuned then chan.pos, chan.entry = 0, "right" end
        chan_tune(true)
        pcall(vise.events.emit, "vicetube.play", { url = url, title = item.title, channel = item.channel, dur = item.dur })
    else
        chan_on({ url = url, title = item.title, channel = item.channel, dur = item.dur })
    end
    if chan.on then
        app_status("Casting to your TV")
        -- the TVs need our one screen: close the app (the phone goes back to its home screen)
        if glass_own() == chan.rt then app_close() end
    else
        app.now = nil
        app_status("No TV in this room. Look at it once, then Cast.")
        pcall(vise.events.emit, "vicetube.notv", nil)
    end
end

local function set_paused(p: boolean)
    chan.user_paused = p
    if chan.tuned or p then
        pcall(vise.events.emit, if p then "vicetube.pause" else "vicetube.resume", nil)
    end
    app_status(if p then "Paused" else "Playing")
end

local function open_keyboard()
    local okui, UI = pcall(require, "ui_kit")
    if not okui or type(UI) ~= "table" or type(UI.keyboard) ~= "function" then
        app_status("Keyboard not available")
        log("app: ui_kit keyboard missing: " .. tostring(UI))
        return
    end
    app.kb_open = true
    local ok, err = pcall(function()
        UI.keyboard({
            title = "Search ViceTube",
            max = 40,
            on_done = function(text: string)
                app.kb_open = false
                app.kb_linger = 10
                if type(text) == "string" and #text > 0 then app_search(text, text) end
            end,
            on_cancel = function()
                app.kb_open = false
                app.kb_linger = 10
            end,
        }):open()
    end)
    if not ok then
        app.kb_open = false
        log("app: keyboard failed: " .. tostring(err))
    end
end

-- Buttons: the game's control actions (any pad the game reads, DualSense
-- included) on the player and frontend control sets, plus vise.input.
-- The phone's own actions come first: while our app is up we read them and
-- switch them off, so the stock phone under us doesn't move.
local ACT_ORDER = { "up", "down", "left", "right", "accept", "back" }
local PAD_BITS = { "up", "down", "left", "right", "accept", "back", "alt", "extra" }
local ACT_NAMES: { [string]: { string } } = {
    up = { "INPUT_CELLPHONE_UP", "INPUT_PHONE_UP", "INPUT_GAME_MENU_UP", "INPUT_SCRIPT_PAD_UP", "INPUT_FRONTEND_UP", "INPUT_UI_UP" },
    down = { "INPUT_CELLPHONE_DOWN", "INPUT_PHONE_DOWN", "INPUT_GAME_MENU_DOWN", "INPUT_SCRIPT_PAD_DOWN", "INPUT_FRONTEND_DOWN", "INPUT_UI_DOWN" },
    left = { "INPUT_CELLPHONE_LEFT", "INPUT_PHONE_LEFT", "INPUT_GAME_MENU_LEFT", "INPUT_SCRIPT_PAD_LEFT", "INPUT_FRONTEND_LEFT", "INPUT_UI_LEFT" },
    right = { "INPUT_CELLPHONE_RIGHT", "INPUT_PHONE_RIGHT", "INPUT_GAME_MENU_RIGHT", "INPUT_SCRIPT_PAD_RIGHT", "INPUT_FRONTEND_RIGHT", "INPUT_UI_RIGHT" },
    accept = { "INPUT_CELLPHONE_SELECT", "INPUT_CELLPHONE_ACCEPT", "INPUT_PHONE_SELECT", "INPUT_PHONE_ACCEPT", "INPUT_GAME_MENU_ACCEPT",
        "INPUT_FRONTEND_ACCEPT", "INPUT_SCRIPT_RDOWN", "INPUT_UI_ACCEPT" },
    back = { "INPUT_CELLPHONE_CANCEL", "INPUT_CELLPHONE_BACK", "INPUT_PHONE_CANCEL", "INPUT_PHONE_BACK", "INPUT_GAME_MENU_CANCEL",
        "INPUT_FRONTEND_CANCEL", "INPUT_SCRIPT_RRIGHT", "INPUT_UI_CANCEL" },
}
-- the kit's menu actions (traced in game), in case the names above miss
local ACT_RAW: { [string]: { number } } = {
    up = { 0x911CB09E, 0x0DC15ADD, 0x6319DB71 },
    down = { 0x4403F97F, 0xB1DA5574, 0x05CA7C52 },
    left = { 0xAD7FCC5B, 0x1AF81D9E, 0xA65EBAB4 },
    right = { 0x65F9EC5B, 0x82A9B758, 0xDEB34313 },
    accept = { 0x43DBF61F, 0x37933367, 0xC7B5340A },
    back = { 0x308588E6, 0x22A3B800, 0x156F7119 },
}
local ACT: { [string]: { { h: number, name: string } } } = {}
for _, a in ipairs(ACT_ORDER) do
    local list = {}
    local seen: { [number]: boolean } = {}
    for _, n in ipairs(ACT_NAMES[a]) do
        local h = vise.joaat(n)
        if not seen[h] then seen[h] = true table.insert(list, { h = h, name = n }) end
    end
    for _, h in ipairs(ACT_RAW[a]) do
        if not seen[h] then seen[h] = true table.insert(list, { h = h, name = string.format("0x%08X", h) }) end
    end
    ACT[a] = list
end
local PAD_SETS = { 0, 2 }
local ACT_KEYS: { [string]: { string } } = {
    up = { "UP" }, down = { "DOWN" }, left = { "LEFT" }, right = { "RIGHT" },
    accept = { "RETURN" }, back = { "BACK" },
}
local ACT_PAD: { [string]: string } = {
    up = "DPAD_UP", down = "DPAD_DOWN", left = "DPAD_LEFT", right = "DPAD_RIGHT", accept = "A", back = "B",
}

-- The home grid under our app still moves its focus when the D-pad is
-- pressed: a move of 1 slot is left/right, 4 slots is up/down. Used only until
-- the plugin's controller reader has been heard from.
local function focus_action(): string?
    local ok, st = pcall(vise.gameui.phone.screen_state)
    if not ok or type(st) ~= "table" then return nil end
    local slot = st.focused_slot
    if type(slot) ~= "number" then return nil end
    local was = app.focus_slot
    app.focus_slot = slot
    if was == nil or slot == was then return nil end
    if app.focus_said < 12 then
        app.focus_said += 1
        log(string.format("app: phone focus slot %d -> %d (%s, home %s)", was, slot, tostring(st.focused_app_kind), tostring(st.home_active)))
    end
    local d = slot - was
    if d == 1 or d == -3 then return "right" end
    if d == -1 or d == 3 then return "left" end
    if d >= 4 then return "down" end
    if d <= -4 then return "up" end
    return nil
end

local function read_action(): string?
    local hit: string? = nil
    local how = ""
    if #app.padq > 0 then
        hit = table.remove(app.padq, 1)
        how = "the controller (plugin)"
    end
    if hit == nil and not app.pad_seen then
        local f = focus_action()
        if f ~= nil then hit, how = f, "the phone's focus" end
    elseif app.pad_seen then
        focus_action() -- keep the slot current
    end
    for _, name in ipairs(ACT_ORDER) do
        local down = false
        local which = ""
        for _, act in ipairs(ACT[name]) do
            for _, pad in ipairs(PAD_SETS) do
                local ok, r = call("PAD::IS_CONTROL_PRESSED", "i32,u32->b", pad, act.h)
                if ok and r == true then
                    down, which = true, act.name .. "@" .. pad
                    break
                end
            end
            if down then break end
        end
        local was = app.prev[name] == true
        app.prev[name] = down
        if down and not was and hit == nil then hit, how = name, which end
        if hit == nil then
            for _, k in ipairs(ACT_KEYS[name]) do
                local ok, r = pcall(vise.input.just_pressed, k)
                if ok and r == true then hit, how = name, "key " .. k break end
            end
        end
        if hit == nil then
            local ok, r = pcall(vise.input.pad_just_pressed, ACT_PAD[name])
            if ok and r == true then hit, how = name, "vise pad " .. ACT_PAD[name] end
        end
    end
    if hit == nil then return nil end
    -- one press can show up from two sources a tick apart
    local now = clock_ms
    if how ~= "the controller (plugin)" and hit == app.last_act and now - app.last_act_at < 120 then return nil end
    app.last_act, app.last_act_at = hit, now
    local said_key = hit .. how
    if not app.said[said_key] then
        app.said[said_key] = true
        log("app: " .. hit .. " came from " .. how)
    end
    return hit
end

local function block_phone_buttons()
    for _, name in ipairs(ACT_ORDER) do
        for _, act in ipairs(ACT[name]) do
            for _, pad in ipairs(PAD_SETS) do
                call("PAD::DISABLE_CONTROL_ACTION", "i32,u32,b->", pad, act.h, false)
            end
        end
    end
end

local function app_act(a: string)
    if app.screen == "video" then
        if a == "left" or a == "up" then app.vbtn = 1
        elseif a == "right" or a == "down" then app.vbtn = 2
        elseif a == "back" then app.screen = "list"
        elseif a == "accept" then
            if app.vbtn == 1 then
                cast(app.pick)
                app.screen = "list"
            else
                app.screen = "list"
            end
        end
        return
    end
    local list = chips()
    if a == "up" then
        app.row = math.max(0, app.row - 1)
    elseif a == "down" then
        app.row = math.min(#app.items, app.row + 1)
    elseif a == "left" and app.row == 0 then
        app.chip = math.max(1, app.chip - 1)
    elseif a == "right" and app.row == 0 then
        app.chip = math.min(#list, app.chip + 1)
    elseif a == "back" then
        if app.title ~= "Home" and not app.loading then
            app_search(HOME_Q, "Home")
        else
            app_close()
        end
    elseif a == "accept" then
        if app.row == 0 then
            local c = list[math.clamp(app.chip, 1, #list)]
            if c == "Search" then open_keyboard()
            elseif c == "Pause" then set_paused(true)
            elseif c == "Play" then set_paused(false)
            elseif c == "Stop" then
                chan_off(false)
                app.now = nil
                app.chip = 1
                app_status("Stopped")
            elseif TOPIC_Q[c] then app_search(TOPIC_Q[c], c)
            end
        else
            local item = app.items[app.row]
            if item ~= nil then
                app.pick = item
                app.vbtn = 1
                app.screen = "video"
            end
        end
    end
end


local function dur_text(d: any): string
    local s = tonumber(d) or 0
    if s <= 0 then return "" end
    local h = math.floor(s / 3600)
    local m = math.floor((s % 3600) / 60)
    local sec = math.floor(s % 60)
    if h > 0 then return string.format("%d:%02d:%02d", h, m, sec) end
    return string.format("%d:%02d", m, sec)
end

------------------------------------------------------------------------
-- Drawing the app ON the phone (the phone's own screen, game sprites)
------------------------------------------------------------------------
-- "own": our render target goes on the phone's screen (like the TV).
-- "phone": we draw into the phone's own screen target.
-- NUMPAD7 switches while the app is open.
local glass = {
    mode = "own",
    phone = nil :: string?,
    rid = 0,
    own = 0,
    shared = false,
    bound = nil :: string?,
    find_wait = 0.0,
    said = {} :: { [string]: boolean },
    pics = {} :: { [string]: any },
    pic_order = {} :: { string },
}
local GW, GH = 864, 1536 -- the phone's screen layout size (MV_Phone)

local okd, Draw = pcall(require, "ui_kit_draw")
if not okd then Draw = nil end

local function glass_say(key: string, msg: string)
    if not glass.said[key] then
        glass.said[key] = true
        log(msg)
    end
end

-- The phone in the player's hand
local function find_phone(): string?
    local okp, ped = call("PLAYER::PLAYER_PED_ID", "->h")
    if not okp or ped == nil then return nil end
    for _, side in ipairs({ "RIGHT", "LEFT" }) do
        local ok, e = call("ENTITY::_GET_ENTITY_ATTACHED_TO_PED_" .. side .. "_HAND", "h->h", ped)
        if ok and type(e) == "string" and e ~= string.rep("\0", #e) then
            local okh, rt = call("ENTITY::_GET_RENDERTARGET_HASH_OF_ENTITY", "h,i32->u32", e, 0)
            local okr, rid = call("HUD::_GET_ENTITY_RENDER_TARGET_ID", "h,i32->i32", e, 0)
            glass_say("phone" .. side .. tostring(rt), string.format("app: %s hand holds %s, screen hash %s, render id %s",
                side, hex(e), tostring(okh and rt), tostring(okr and rid)))
            if okh and type(rt) == "number" and rt ~= 0 then
                return e
            end
        end
    end
    return nil
end

local function glass_unbind()
    if glass.bound ~= nil then
        call("GRAPHICS::_UPDATE_RENDER_TARGET_ON_ENTITY", "h,i32,i32->i32", glass.bound, 0, -1)
        call("GRAPHICS::_REMOVE_PER_ENTITY_RENDER_TARGET", "h->", glass.bound)
        log("app: gave the phone its own screen back")
        glass.bound = nil
    end
end

-- Finds the phone and the render id to draw into. Returns false while not ready.
local function glass_ready(dt: number): boolean
    if glass.shared and chan.on and not chan.lent then
        -- one screen only: the phone app borrows it from the TVs while it is open
        chan_lend(true)
    end
    glass.find_wait -= dt
    if glass.phone == nil or glass.find_wait <= 0 then
        glass.find_wait = 1.0
        local p = find_phone()
        if p ~= glass.phone then
            glass_unbind()
            glass.phone = p
            glass.rid = 0
        end
    end
    if glass.phone == nil then
        glass_say("nophone", "app: no phone found in the player's hands")
        return false
    end
    local phone = glass.phone :: string
    if glass.mode == "own" then
        if glass.own == 0 then
            local ok, id = call("GRAPHICS::_ALLOCATE_RENDER_TARGET", "i32,i32,i32,b->i32", 432, 768, 0x1C, false)
            if ok and type(id) == "number" and id > 0 and chan.rt ~= 0 and id == chan.rt then
                -- the TV already has this screen: try for another one
                local other = second_screen(id, "app")
                if other ~= 0 then
                    glass.own = other
                    log("app: own phone screen " .. other .. " (TV screen " .. chan.rt .. ")")
                else
                    log("app: only one screen to share: the TV shows the video once the app is closed")
                    glass.own = id
                    glass.shared = true
                end
            elseif ok and type(id) == "number" and id > 0 then
                glass.own = id
                log("app: own phone screen " .. id .. " (TV screen " .. chan.rt .. ")")
            else
                glass_say("alloc", "app: could not make a phone screen")
                return false
            end
        end
        if glass.bound ~= phone then
            local ok, r = call("GRAPHICS::_UPDATE_RENDER_TARGET_ON_ENTITY", "h,i32,i32->i32", phone, 0, glass.own)
            log("app: put our screen on the phone: " .. tostring(ok and r))
            glass.bound = phone
        end
        glass.rid = glass.own
    else
        glass_unbind()
        if glass.rid == 0 then
            local ok, rid = call("HUD::_GET_ENTITY_RENDER_TARGET_ID", "h,i32->i32", phone, 0)
            if ok and type(rid) == "number" and rid > 0 then
                glass.rid = rid
                log("app: drawing into the phone's own screen " .. rid)
            else
                glass_say("norid", "app: the phone has no screen id (" .. tostring(rid) .. ")")
                return false
            end
        end
    end
    return true
end

local function glass_close()
    glass_unbind()
    if chan.lent then chan_lend(false) end
    glass.phone = nil
    glass.rid = 0
end

glass_own = function() return glass.own end

glass_clash = function(id: number)
    if glass.own ~= 0 and glass.own == id then
        local other = second_screen(id, "app")
        if other ~= 0 then
            log("app: the phone now has its own screen " .. other .. " (TV " .. id .. ")")
            glass_unbind()
            glass.own = other
            glass.rid = 0
        else
            -- one screen only: the phone keeps it while the app is open, the TV gets the video when it closes
            log("app: only one screen to share: the TV shows the video once the app is closed")
            glass.shared = true
        end
    end
end

-- Thumbnails as game pictures (at most 12 held; the game holds 32 sets in all)
local function thumb_pic(id: string): any
    local p = glass.pics[id]
    if p ~= nil then return if p == false then nil else p end
    if not (CACHE_OK and app.thumbs[id]) then return nil end
    local name = "vt_" .. id
    local ok, key = pcall(vise.gameui.picture_load, "vicetube_cache/" .. id .. ".jpg", name)
    if ok and type(key) == "string" then
        p = { key = key, name = name }
        glass.pics[id] = p
        table.insert(glass.pic_order, id)
        while #glass.pic_order > 12 do
            local old = table.remove(glass.pic_order, 1) :: string
            local op = glass.pics[old]
            if type(op) == "table" then pcall(vise.gameui.picture_release, op.key) end
            glass.pics[old] = nil
        end
        return p
    end
    glass.pics[id] = false
    return nil
end

local WHITE = { 255, 255, 255, 1 }
local MUTED = { 170, 170, 170, 1 }
local DARK = { 15, 15, 15, 1 }
local CARD = { 39, 39, 39, 1 }
local SEL = { 60, 60, 60, 1 }
local RED = { 235, 30, 40, 1 }
local BLACK = { 0, 0, 0, 1 }

local function g_thumb(id: string, x: number, y: number, w: number, h: number)
    local D = Draw :: any
    local p = thumb_pic(id)
    if p ~= nil then
        D.image(p, x, y, w, h, WHITE)
    else
        D.round_rect(x, y, w, h, 8, CARD)
        D.round_rect(x + w / 2 - 14, y + h / 2 - 10, 28, 20, 6, SEL)
    end
end

local function g_logo(x: number, y: number)
    local D = Draw :: any
    D.round_rect(x, y, 40, 28, 8, RED)
    for i = 0, 11 do
        local hh = (12 - i) * 0.9
        D.rect(x + 15 + i, y + 14 - hh, 1.2, hh * 2, WHITE)
    end
end

-- Lays the app out in UI units: 1080 high, 607.5 wide (the phone's 9:16)
local function glass_paint()
    local D = Draw :: any
    local W, H = D.width(), D.height()
    D.rect(0, 0, W, H, DARK)
    -- top bar
    g_logo(24, 28)
    D.text("ViceTube", 74, 26, { size = 34, color = WHITE, face = "bold" })
    if chan.on then
        D.text(if chan.user_paused then "PAUSED" else "ON TV", W - 24, 32, { size = 24, color = RED, face = "bold", align = "right" })
    end
    local y = 84
    if app.screen == "video" and app.pick ~= nil then
        local it = app.pick
        local tw = W - 48
        local th = tw * 9 / 16
        g_thumb(tostring(it.id), 24, y, tw, th)
        y += th + 20
        local _, hh = D.text(tostring(it.title), 24, y, { size = 30, color = WHITE, face = "bold", wrap = tw })
        y += (hh or 40) + 10
        local meta = tostring(it.channel or "")
        local d = dur_text(it.dur)
        if d ~= "" then meta = meta .. "   " .. d end
        D.text(meta, 24, y, { size = 24, color = MUTED, max_width = tw })
        y += 56
        local bw, bh = (W - 72) / 2, 64
        D.round_rect(24, y, bw, bh, bh / 2, RED)
        if app.vbtn == 1 then D.frame(24, y, bw, bh, 3, WHITE) end
        D.text(if chan.on then "Play on TV" else "Cast to TV", 24 + bw / 2, y + 16, { size = 28, color = WHITE, face = "bold", align = "center" })
        D.round_rect(48 + bw, y, bw, bh, bh / 2, CARD)
        if app.vbtn == 2 then D.frame(48 + bw, y, bw, bh, 3, WHITE) end
        D.text("Back", 48 + bw + bw / 2, y + 16, { size = 28, color = WHITE, face = "bold", align = "center" })
    else
        -- chips
        local list = chips()
        local chip_h = 52
        local widths = {}
        for i, c in ipairs(list) do
            local w = D.measure(c, 26)
            widths[i] = (w or 60) + 40
        end
        local before = 0
        for i = 1, app.chip - 1 do before += widths[i] + 12 end
        local x = 24 - math.max(0, before + widths[math.clamp(app.chip, 1, #list)] - (W - 48))
        for i, c in ipairs(list) do
            local on = app.row == 0 and i == app.chip
            local active = c == app.title
            local bg = if on then WHITE elseif active then SEL else CARD
            D.round_rect(x, y, widths[i], chip_h, chip_h / 2, bg)
            D.text(c, x + 20, y + 12, { size = 26, color = if on then BLACK else WHITE, face = "bold" })
            x += widths[i] + 12
        end
        y += chip_h + 20
        local bottom = H - (if app.now ~= nil and chan.on then 84 elseif app.remote_url ~= "" then 176 else 16)
        if app.loading then
            D.text("Loading " .. app.title .. "...", 24, y + 10, { size = 28, color = MUTED })
        elseif #app.items == 0 then
            D.text(if app.why ~= "" then app.why else "Nothing here yet", 24, y + 10, { size = 26, color = MUTED, wrap = W - 48 })
        else
            local row_h = 150
            local fit = math.max(1, math.floor((bottom - y) / row_h))
            if app.row > 0 then
                if app.row <= app.scroll then app.scroll = app.row - 1 end
                if app.row > app.scroll + fit then app.scroll = app.row - fit end
            else
                app.scroll = 0
            end
            for i = app.scroll + 1, math.min(#app.items, app.scroll + fit) do
                if D.full() then break end
                local it = app.items[i]
                local ry = y + (i - app.scroll - 1) * row_h
                if i == app.row then D.round_rect(12, ry - 8, W - 24, row_h - 6, 14, SEL) end
                local tw, th = 224, 126
                g_thumb(tostring(it.id), 24, ry, tw, th)
                local d = dur_text(it.dur)
                if d ~= "" then
                    local dw = (D.measure(d, 20) or 40) + 12
                    D.round_rect(24 + tw - dw - 6, ry + th - 34, dw, 28, 6, { 0, 0, 0, 0.8 })
                    D.text(d, 24 + tw - dw, ry + th - 32, { size = 20, color = WHITE })
                end
                local tx = 24 + tw + 18
                local maxw = W - 24 - tx
                local _, hh = D.text(tostring(it.title), tx, ry, { size = 24, color = WHITE, wrap = maxw, max_width = maxw })
                local lines = math.min(2, math.max(1, math.floor(((hh or 30) + 5) / 30)))
                D.text(tostring(it.channel or ""), tx, ry + math.min(hh or 30, 64) + 8, { size = 20, color = MUTED, max_width = maxw })
                local _ = lines
            end
        end
        -- now playing bar
        if app.now ~= nil and chan.on then
            D.rect(0, H - 76, W, 76, CARD)
            D.rect(0, H - 76, W * 0.35, 4, RED)
            D.text((if chan.user_paused then "Paused: " else "On TV: ") .. tostring(app.now.title), 24, H - 56,
                { size = 24, color = WHITE, max_width = W - 48 })
        end
    end
    if app.status ~= "" and clock_ms < app.status_until then
        local mw = (D.measure(app.status, 24) or 200) + 40
        D.round_rect((W - mw) / 2, H - 170, mw, 52, 26, SEL)
        D.text(app.status, W / 2, H - 158, { size = 24, color = WHITE, align = "center" })
    end
    if app.remote_url ~= "" and not (app.now ~= nil and chan.on) and app.screen ~= "video" then
        -- where the queue page is (your real phone or PC)
        D.rect(0, H - 168, W, 168, { 15, 15, 15, 0.97 })
        local tx = 24
        if app.qr ~= nil then
            D.image(app.qr, 24, H - 156, 144, 144, WHITE)
            tx = 186
        end
        D.text("Queue videos from your phone", tx, H - 140, { size = 24, color = WHITE, face = "bold", max_width = W - tx - 16 })
        D.text(if app.qr ~= nil then "Point your phone camera here, or open:" else "Open this in your phone's browser:",
            tx, H - 104, { size = 20, color = { 170, 170, 170, 1 }, max_width = W - tx - 16 })
        D.text((string.gsub(app.remote_url, "^http://", "")), tx, H - 74, { size = 22, color = WHITE, max_width = W - tx - 16 })
    end
end

local function glass_tick(dt: number)
    if Draw == nil then
        glass_say("nodraw", "app: ui_kit_draw is missing, can't draw on the phone")
        return
    end
    if not glass_ready(dt) then return end
    local D = Draw :: any
    D.begin_frame(dt)
    D.set_screen(GW, GH)
    call("GRAPHICS::SET_SCRIPT_GFX_DRAW_ORDER", "i32->", 4)
    call("HUD::SET_TEXT_RENDER_ID", "i32->", glass.rid)
    local ok, err = pcall(glass_paint)
    call("HUD::SET_TEXT_RENDER_ID", "i32->", default_rid)
    D.end_frame()
    D.set_screen(1920, 1080)
    if not ok then glass_say("paint" .. tostring(err), "app: drawing failed: " .. tostring(err)) end
    glass_say("drawn" .. glass.mode, "app: drawing on the phone (" .. glass.mode .. ", screen " .. glass.rid .. ", backend " .. tostring(D.backend()) .. ")")
end

local font_wait = 0.0
-- The game's own TV volume/channel controls (D-pad) while ViceTube is on the TV
-- crashed the game once: keep the D-pad's script/menu actions away from the TV
-- while watching (the phone's own button is left alone), and note which
-- actions the D-pad shows up as, to find the TV's exact ones.
-- (D-pad only: v0.30 also held back stick/face-button actions and you couldn't get up)
local TV_GUARD = { "INPUT_SCRIPT_PAD_UP", "INPUT_SCRIPT_PAD_DOWN", "INPUT_SCRIPT_PAD_LEFT", "INPUT_SCRIPT_PAD_RIGHT" }
local TV_GUARD_H: { { h: number, name: string } } = {}
for _, n in ipairs(TV_GUARD) do table.insert(TV_GUARD_H, { h = vise.joaat(n), name = n }) end

local function tv_guard()
    for _, a in ipairs(TV_GUARD_H) do
        -- left/right: only the way you came onto ViceTube (the game already moved that way);
        -- the other way goes to the game, which takes it back to the channel before
        local skip = (a.name == "INPUT_SCRIPT_PAD_LEFT" and chan.entry ~= "left")
            or (a.name == "INPUT_SCRIPT_PAD_RIGHT" and chan.entry ~= "right")
        if skip then continue end
        for _, pad in ipairs({ 0, 2 }) do
            if not app.tv_said[a.name] then
                local ok, r = call("PAD::IS_CONTROL_PRESSED", "i32,u32->b", pad, a.h)
                if ok and r == true then
                    app.tv_said[a.name] = true
                    log("tv: a button showed up as " .. a.name .. "@" .. pad .. " (kept from the game while ViceTube is on)")
                end
            end
            call("PAD::DISABLE_CONTROL_ACTION", "i32,u32,b->", pad, a.h, false)
        end
    end
end

local function app_tick(dt: number)
    local want_pad = app.open or chan.on
    if want_pad ~= app.pad_watch then
        app.pad_watch = want_pad
        pcall(vise.events.emit, "vicetube.pad_watch", { on = want_pad })
    end
    if chan.on and chan.tuned and chan.near and not app.open then tv_guard() end
    icon_step()
    tile_step()
    if app.tile ~= nil then
        local ok, n = pcall(vise.gameui.phone.app_poll, app.tile)
        if ok and type(n) == "number" and n > 0 and not app.open then app_open(true) end
    end
    if I_pressed("NUMPAD8") then
        if app.open then
            app_close()
            glass_close()
        else
            app_open(false)
        end
    end
    if app.kb_open or app.kb_linger > 0 then
        local okui, UI = pcall(require, "ui_kit")
        if okui and type(UI) == "table" then
            local In = UI.input
            if app.pad_seen and type(In) == "table" and type(In.set_test) == "function" then
                -- the kit can't see a DualSense here: give it the plugin's buttons (+ arrows/Enter/Backspace)
                local held = {}
                for i, n in ipairs(PAD_BITS) do
                    held[n] = bit32.band(app.pad_held, bit32.lshift(1, i - 1)) ~= 0
                end
                local function kd(k: string): boolean
                    local ok, r = pcall(vise.input.is_down, k)
                    return ok and r == true
                end
                held.up = held.up or kd("UP")
                held.down = held.down or kd("DOWN")
                held.left = held.left or kd("LEFT")
                held.right = held.right or kd("RIGHT")
                held.accept = held.accept or kd("RETURN")
                held.back = held.back or kd("BACK")
                pcall(In.set_test, held)
            end
            pcall(UI.tick, dt)
            if not app.kb_open and type(In) == "table" and type(In.set_test) == "function" then pcall(In.set_test, nil) end
        end
        if not app.kb_open then app.kb_linger -= 1 end
        return
    end
    if not app.open then return end
    -- the phone was put away
    if app.via_tile then
        local ok, is_open = pcall(vise.gameui.phone.is_open)
        if ok and is_open == false then
            app.closed_for += dt
            if app.closed_for > 0.3 then
                app_close()
                glass_close()
                return
            end
        else
            app.closed_for = 0
        end
    end
    if I_pressed("NUMPAD7") then
        glass_close()
        glass.mode = if glass.mode == "own" then "phone" else "own"
        say("phone drawing way: " .. glass.mode)
    end
    local a = read_action()
    block_phone_buttons()
    if a ~= nil then app_act(a) end
    if not app.open then
        glass_close()
        return
    end
    glass_tick(dt)
end

-- The plugin turns the left stick into up/down/left/right too (for the app). By the TV
-- only the D-pad counts: walking away must not change the volume or the channel.
local MOVE_UD, MOVE_LR = vise.joaat("INPUT_MOVE_UD"), vise.joaat("INPUT_MOVE_LR")
local function left_stick_pushed(): boolean
    for _, a in ipairs({ MOVE_UD, MOVE_LR }) do
        local ok, v = call("PAD::GET_CONTROL_NORMAL", "i32,u32->f32", 0, a)
        if not (ok and type(v) == "number" and math.abs(v) > 0.3) then
            ok, v = call("PAD::GET_CONTROL_UNBOUND_NORMAL", "i32,u32->f32", 0, a)
        end
        if ok and type(v) == "number" and math.abs(v) > 0.3 then
            if not app.said["stick"] then
                app.said["stick"] = true
                log(string.format("tv: left stick seen (%.2f), not a TV button", v))
            end
            return true
        end
    end
    -- walking = not using the TV
    local okp, ped = call("PLAYER::PLAYER_PED_ID", "->h")
    if okp then
        local oks, sp = call("ENTITY::GET_ENTITY_SPEED", "h->f32", ped)
        if oks and type(sp) == "number" and sp > 0.4 then return true end
    end
    return false
end

pcall(vise.events.on, "vicetube.pad", function(p: any)
    if type(p) ~= "table" then return end
    if not app.pad_seen then
        app.pad_seen = true
        log("app: the plugin reads the controller")
    end
    if type(p.held) == "number" then app.pad_held = p.held end
    if type(p.btn) == "string" and app.open and not app.kb_open and #app.padq < 8 then
        table.insert(app.padq, p.btn)
    elseif type(p.btn) == "string" and not app.open and chan.on and chan.near and not left_stick_pushed() then
        -- watching TV: D-pad up / down = ViceTube volume, left / right = change channel
        if (p.btn == "left" or p.btn == "right") and clock_ms >= chan.flip_at then
            chan.flip_at = clock_ms + 350 -- a held button repeats: one flip per press
            chan.snap_at, chan.snap_dir = clock_ms + 1200, p.btn -- learn: which game movie is on now
            -- ViceTube is slot 0 of a ring: 0 = ViceTube, 1..n = the game's channels
            -- (1 = the one after ViceTube, n = the one before it)
            local n = chan.nch
            if chan.tuned then
                chan.pos = if p.btn == "right" then 1 else n
                chan_tune(false)
            else
                chan.pos += if p.btn == "right" then 1 else -1
                if chan.pos > n or chan.pos < 1 then
                    chan.pos = 0
                    chan.entry = p.btn -- the game moved too; it must not move again on the way out this way
                    chan_tune(true)
                end
            end
            log(string.format("channel: flip %s -> %s (ring of %d)", p.btn,
                if chan.pos == 0 then "ViceTube" else "game channel " .. chan.pos, n + 1))
        elseif chan.tuned and p.btn == "up" then pcall(vise.events.emit, "vicetube.volume", { step = 0.05 })
        elseif chan.tuned and p.btn == "down" then pcall(vise.events.emit, "vicetube.volume", { step = -0.05 }) end
    end
end)

-- The queue page (your real phone or PC) and the browser extension
pcall(vise.events.on, "vicetube.remote", function(p: any)
    if type(p) ~= "table" then return end
    if p.cmd == "play" and type(p.item) == "table" and type(p.item.id) == "string" then
        log("remote: play from the queue page")
        cast(p.item)
    elseif p.cmd == "pause" then
        if chan.on then set_paused(true) end
    elseif p.cmd == "resume" then
        if chan.on then set_paused(false) end
    elseif p.cmd == "stop" then
        app.now = nil
        if chan.on then chan_off(false) end
    elseif p.cmd == "volume" and type(p.v) == "number" then
        pcall(vise.subtitle.show, string.format("ViceTube volume %d%%", math.floor(p.v * 100 + 0.5)), 1500)
    elseif p.cmd == "copied" and type(p.msg) == "string" then
        local t = if type(p.title) == "string" and p.title ~= "" then p.title else "your link"
        pcall(vise.subtitle.show, "ViceTube: " .. t .. " - " .. p.msg, 3000)
    elseif p.cmd == "qr" and type(p.name) == "string" then
        app.qr = { key = vise.mm3_64(p.name), name = p.name }
    elseif p.cmd == "address" and type(p.url) == "string" then
        app.remote_url = p.url
        if not app.said["remote_url"] then
            app.said["remote_url"] = true
            -- shown on screen only (not written to the log)
            pcall(vise.subtitle.show, "ViceTube queue: open " .. p.url .. " on your phone or PC", 10000)
        end
    end
end)
pcall(vise.events.emit, "vicetube.hello", nil)

pcall(vise.events.on, "vicetube.results", function(p: any)
    if type(p) ~= "table" then return end
    app.loading = false
    app.items = if type(p.items) == "table" then p.items else {}
    app.why = if p.why then tostring(p.why) else ""
    app.row = if #app.items > 0 then math.max(app.row, 0) else 0
    log("app: " .. #app.items .. " videos" .. (if app.why ~= "" then " (" .. app.why .. ")" else ""))
end)
pcall(vise.events.on, "vicetube.thumb", function(p: any)
    if type(p) == "table" and type(p.id) == "string" then app.thumbs[p.id] = true end
end)
pcall(vise.events.on, "vicetube.ready", function(p: any)
    log("app: cache ready, fonts " .. tostring(type(p) == "table" and p.fonts))
end)

------------------------------------------------------------------------
-- Tick
------------------------------------------------------------------------
local started = false
vise.on_tick(function(dt: number)
    clock_ms += (dt or 0) * 1000
    flush_log()
    if not N.available() then return end
    if not started then
        started = true
        local ok, r = call("HUD::GET_DEFAULT_SCRIPT_RENDERTARGET_RENDER_ID", "->i32")
        if ok and type(r) == "number" then default_rid = r end
        log(string.format("loaded v0.33: %d models in list, default render id %d. NUMPAD1 look, NUMPAD5 near, NUMPAD4 old scan, NUMPAD2 screen test, NUMPAD3 ViceTube + YouTube test, NUMPAD9 ViceTube + clip, NUMPAD8 phone app, NUMPAD7 phone drawing way, NUMPAD6 single ways, NUMPAD0 stop", (if load_catalog() then MODEL_COUNT else 0), default_rid))
    end
    local I = vise.input
    if I.just_pressed("NUMPAD1") then look() end
    if I.just_pressed("NUMPAD5") then near() end
    if I.just_pressed("NUMPAD4") and not scan.active then start_scan() end
    if I.just_pressed("NUMPAD2") then
        screen_test = not screen_test
        logged_draw = false
        if screen_test then make_our_picture() end
        say(screen_test and "screen test ON: you should see 1 to 3 pictures in the middle" or "screen test off")
    end
    if I.just_pressed("NUMPAD3") then if chan.on then chan_off(false); say("normal TV") else chan_on({ url = TEST_URL }) end end
    if I.just_pressed("NUMPAD9") then if chan.on then chan_off(false); say("normal TV") else chan_on({ file = "clip.mp4" }) end end
    if I.just_pressed("NUMPAD6") then next_way() end
    if I.just_pressed("NUMPAD0") then stop_all() end

    if scan.active then scan_tick() end
    if screen_test then screen_test_tick() end
    if tv_way > 0 then tv_tick() end
    if show.on then show_tick() end
    chan_tick()
    room_tick()
    app_tick(dt)
    if chan.on and (I.just_pressed("ADD") or I.just_pressed("SUBTRACT")) then
        local step = if I.just_pressed("ADD") then 0.05 else -0.05
        room.bright = math.clamp(math.floor((room.bright + step) * 100 + 0.5) / 100, 0.1, 1.5)
        room_send_look()
        say(string.format("TV brightness %d%%", math.floor(room.bright * 100 + 0.5)))
        log(string.format("channel: brightness %.2f", room.bright))
    end
end)
