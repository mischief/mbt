-- The add option dht and the session option dht_torrents select the torrents
-- the session announces on the DHT.
local mbt = require("mbt")

local tmp = os.tmpname()
os.remove(tmp)
assert(os.execute("mkdir -p " .. tmp .. "/one " .. tmp .. "/two"))

local function make(dir, name)
	local path = tmp .. "/" .. dir .. "/" .. name
	local f = assert(io.open(path, "wb"))
	f:write(string.rep(name .. " ", 5000))
	f:close()
	local torrent = assert(mbt.create(path, {piece_length = 16384}))
	return torrent, mbt.metainfo(torrent).infohash
end

local function check()
	local node <close> = assert(mbt.dht{port = 0})
	local boot = {"127.0.0.1:" .. node:port()}
	local timers = {maintain_interval_ms = 1000}
	local one = assert(mbt.session{dir = tmp .. "/one", port = 0, dht = true,
	    dht_bootstrap = boot, timers = timers})
	local two = assert(mbt.session{dir = tmp .. "/two", port = 0, dht = true,
	    dht_bootstrap = boot, timers = timers, dht_torrents = false})
	local def1, def1_ih = make("one", "def1")
	local off, off_ih = make("one", "off")
	local def2, def2_ih = make("two", "def2")
	local on, on_ih = make("two", "on")
	local ok
	mbt.run(function()
		assert(assert(one:add_torrent_buf(def1)):wait())
		assert(assert(one:add_torrent_buf(off, {dht = false})):wait())
		assert(assert(two:add_torrent_buf(def2)):wait())
		assert(assert(two:add_torrent_buf(on, {dht = true})):wait())
		local probe <close> = assert(mbt.dht{port = 0})
		assert(probe:bootstrap("127.0.0.1", node:port()))
		local function peers(ih)
			local list = probe:get_peers(ih)
			return list and #list or 0
		end
		local start = mbt.now_ms()
		while (peers(def1_ih) == 0 or peers(on_ih) == 0) and mbt.now_ms() - start < 15000 do
			mbt.sleep(500)
		end
		assert(peers(def1_ih) > 0, "no announce for a default torrent")
		assert(peers(on_ih) > 0, "no announce with dht = true")
		assert(peers(off_ih) == 0, "an announce with dht = false")
		assert(peers(def2_ih) == 0, "an announce with dht_torrents = false")
		ok = true
	end)
	one:close()
	two:close()
	assert(ok)
end

local ok, err = pcall(check)
os.execute("rm -rf " .. tmp)
assert(ok, err)
os.exit(0)
