-- Session counts and the state of each tracker.
local mbt = require("mbt")

local tmp = os.tmpname()
os.remove(tmp)
assert(os.execute("mkdir -p " .. tmp .. "/a " .. tmp .. "/b"))

local function wait(fn, ms)
	local start = mbt.now_ms()
	while not fn() do
		if mbt.now_ms() - start > ms then
			return false
		end
		mbt.sleep(20)
	end
	return true
end

local function check()
	local path = tmp .. "/a/data.bin"
	local f = assert(io.open(path, "wb"))
	f:write(string.rep("stats ", 10000))
	f:close()

	local tr <close> = assert(mbt.tracker{interval = 900})
	local good = "udp://127.0.0.1:" .. tr:port() .. "/announce"
	local bad = "http://127.0.0.1:1/announce"
	local torrent = assert(mbt.create(path, {piece_length = 16384, trackers = {good, bad}}))
	local a = assert(mbt.session{dir = tmp .. "/a", lsd = true})
	local b = assert(mbt.session{dir = tmp .. "/b", lsd = true})
	local d = assert(mbt.session{dir = tmp .. "/b", port = 0, dht = true,
	    dht_bootstrap = false})
	assert(a:stats().dht_nodes == nil and d:stats().dht_nodes == 0)

	mbt.run(function()
		local t = assert(a:add_torrent_buf(torrent))
		assert(t:wait())
		assert(wait(function()
			local st = t:tracker_status()
			return st[1].last_reply > 0 and st[2].failures > 0
		end, 15000), "no tracker answer")
		local st = t:tracker_status()
		assert(#st == 2 and st[1].url == good and st[2].url == bad)
		assert(st[1].error == nil and st[1].interval == 900 and not st[1].pending)
		assert(st[1].last_announce > 0 and st[1].last_reply >= st[1].last_announce)
		assert(st[2].error ~= nil and st[2].interval == 0)

		-- The same torrent in another session shows up over LSD.
		assert(b:add_torrent_buf(torrent))
		assert(wait(function() return a:stats().lsd_peers >= 1 end, 15000), "no LSD peer")
		local s = a:stats()
		assert(s.torrents == 1 and s.lsd_announces >= s.lsd_peers)
		assert(s.bytes_uploaded == a:bytes_uploaded())

		-- seed = true: every piece at once, with no verify.
		local c = assert(mbt.session{dir = tmp .. "/a", port = 0})
		local ct = assert(c:add_torrent_buf(torrent, {seed = true}))
		local cs = ct:stats()
		assert(cs.have_count == mbt.metainfo(torrent).piece_count and cs.state == "seeding", cs.state)
		c:close()
	end)
	a:close()
	b:close()
	d:close()
end

local ok, err = pcall(check)
os.execute("rm -rf " .. tmp)
assert(ok, err)
print("stats: ok")
os.exit(0)
