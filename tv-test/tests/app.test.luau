local T = require("vise_test")

T.test("phone app searches, opens a video and casts it", function()
    T.fake("PLAYER::PLAYER_PED_ID", "h", 1)
    T.fake("ENTITY::GET_ENTITY_COORDS", "v3", 10, 20, 30)
    T.fake("GRAPHICS::_ALLOCATE_RENDER_TARGET", "i32", 77)
    T.wait(500)
    T.press("NUMPAD8")
    T.wait(300)
    local s = T.events("vicetube.search")
    T.truthy(#s > 0, "searches on open")
    T.equal(s[#s].payload.q, "trending videos today")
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
    T.logged("can't see a TV")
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
