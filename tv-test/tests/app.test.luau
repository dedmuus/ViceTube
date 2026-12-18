local T = require("vise_test")

T.test("phone app searches, opens a video and casts it", function()
    T.fake("PLAYER::PLAYER_PED_ID", "h", 1)
    T.fake("ENTITY::GET_ENTITY_COORDS", "v3", 10, 20, 30)
    T.fake("GRAPHICS::_ALLOCATE_RENDER_TARGET", "i32", 77)
    T.fake("ENTITY::_GET_ENTITY_ATTACHED_TO_PED_RIGHT_HAND", "h", 5)
    T.fake("ENTITY::_GET_RENDERTARGET_HASH_OF_ENTITY", "u32", 0xA928F050)
    T.wait(500)
    T.press("NUMPAD8")
    T.wait(300)
    local s = T.events("vicetube.search")
    T.truthy(#s > 0, "searches on open")
    T.equal(s[#s].payload.q, "trending videos today")
    T.wait(1500)
    T.truthy(T.call_count("GRAPHICS::_UPDATE_RENDER_TARGET_ON_ENTITY") > 0, "our screen goes on the phone")
    local ids = T.calls("HUD::SET_TEXT_RENDER_ID", "i32")
    local drew = false
    for _, c in ipairs(ids) do if c[1] == 77 then drew = true end end
    T.truthy(drew, "draws into the phone screen")
    T.equal(T.log_count("drawing failed"), 0)
    T.truthy(T.log_count("drawing on the phone") > 0, "said it draws on the phone")
    vise.events.emit("vicetube.results", { q = "x", items = {
        { id = "aqz-KE-bpKQ", title = "Big Buck Bunny 60fps 4K - Official Blender Foundation Short Film", channel = "Blender", dur = 635 },
        { id = "abcdefghijk", title = "Second", channel = "Someone", dur = 61 },
    } })
    T.wait(300)
    T.press("DOWN")
    T.wait(200)
    T.press("RETURN")
    T.wait(200)
    T.press("RETURN") -- Cast to TV
    T.wait(500)
    -- no TV in front of us in this test: it says so instead of casting
    T.logged("can't find a TV")
    -- a topic chip runs a new search
    T.clear_events()
    T.press("UP")
    T.wait(200)
    for _ = 1, 2 do
        T.press("RIGHT")
        T.wait(200)
    end
    T.press("RETURN")
    T.wait(300)
    local s2 = T.events("vicetube.search")
    T.truthy(#s2 > 0, "topic search")
    T.equal(s2[#s2].payload.q, "gaming highlights")
    T.press("NUMPAD8")
    T.wait(200)
end)

T.test("the controller (read by the plugin) moves the app and Back closes it", function()
    T.fake("PLAYER::PLAYER_PED_ID", "h", 1)
    T.fake("ENTITY::GET_ENTITY_COORDS", "v3", 10, 20, 30)
    T.fake("GRAPHICS::_ALLOCATE_RENDER_TARGET", "i32", 77)
    T.fake("ENTITY::_GET_ENTITY_ATTACHED_TO_PED_RIGHT_HAND", "h", 5)
    T.fake("ENTITY::_GET_RENDERTARGET_HASH_OF_ENTITY", "u32", 0xA928F050)
    T.wait(500)
    T.press("NUMPAD8")
    T.wait(300)
    local w = T.events("vicetube.pad_watch")
    T.truthy(#w > 0 and w[#w].payload.on == true, "asks the plugin to read the controller")
    T.logged("VISE pad: backend")
    vise.events.emit("vicetube.results", { q = "x", items = {
        { id = "aqz-KE-bpKQ", title = "Big Buck Bunny", channel = "Blender", dur = 635 },
    } })
    T.wait(200)
    vise.events.emit("vicetube.pad", { btn = "down" })
    T.wait(100)
    vise.events.emit("vicetube.pad", { btn = "accept" })
    T.wait(200)
    T.logged("came from the controller")
    -- Back: video page -> list -> (Home) -> app closed
    local closed0 = T.log_count("app: closed")
    for _ = 1, 3 do
        if T.log_count("app: closed") > closed0 then break end
        vise.events.emit("vicetube.pad", { btn = "back" })
        T.wait(200)
    end
    T.truthy(T.log_count("app: closed") > closed0, "Back closes the app")
    local w2 = T.events("vicetube.pad_watch")
    T.truthy(w2[#w2].payload.on == false, "stops reading the controller")
end)

T.test("the queue page's commands reach the TV", function()
    T.wait(300)
    local h = T.events("vicetube.hello")
    T.truthy(#h > 0 or T.log_count("loaded v0") > 0, "says hello to the plugin")
    vise.events.emit("vicetube.remote", { cmd = "address", url = "http://192.168.1.5:8742" })
    T.wait(100)
    -- no TV here: it tells the plugin
    T.clear_events()
    vise.events.emit("vicetube.remote", { cmd = "play", item = { id = "aqz-KE-bpKQ", title = "Big Buck Bunny", channel = "Blender", dur = 635 } })
    T.wait(300)
    T.logged("remote: play from the queue page")
    T.truthy(#T.events("vicetube.notv") > 0, "tells the plugin there is no TV")
    T.equal(T.log_count("192.168.1.5"), 0)
end)

T.test("copied links and the QR picture don't break the app", function()
    vise.events.emit("vicetube.remote", { cmd = "qr", name = "vicetube_qr" })
    vise.events.emit("vicetube.remote", { cmd = "copied", msg = "Added to the queue", title = "Big Buck Bunny" })
    T.wait(100)
    T.press("NUMPAD8") -- open the app: the footer draws the QR code
    T.wait(400)
    T.equal(T.log_count("app: drawing failed"), 0)
    -- D-pad left/right with nothing on the TV does nothing
    vise.events.emit("vicetube.pad", { btn = "left" })
    T.wait(100)
    T.equal(T.log_count("flipped to the game"), 0)
    T.press("NUMPAD8")
    T.wait(200)
end)
