-- BEP 44 and 46 items through the session's DHT node, and its handle's life.
local mbt = require("mbt")

local tmp = os.tmpname()
os.remove(tmp)
assert(os.execute("mkdir -p " .. tmp))

local function raises(fn, pattern)
	local ok, err = pcall(fn)
	assert(not ok and tostring(err):find(pattern), tostring(err))
end

-- The BEP 44 signed payload: bencoded salt, seq and v, with no outer dict.
local function payload(salt, seq, raw)
	return "4:salt" .. #salt .. ":" .. salt ..
	    "3:seqi" .. seq .. "e1:v" .. raw
end

local seed = string.rep("\7", 32)
local pk = mbt.ed25519_public_key(seed)
local salt = "feed"

local function check()
	math.randomseed(os.time())
	local port = 20000 + math.random(20000)
	local s = assert(mbt.session{dir = tmp, port = port, dht = true, dht_bootstrap = false})
	local off = assert(mbt.session{dir = tmp, port = port + 1})
	assert(off:dht() == nil)

	local d = assert(s:dht())
	assert(s:dht() == d)
	assert(d:port() == port)

	local nodes = {}
	for i = 1, 4 do
		nodes[i] = assert(mbt.dht())
	end

	mbt.run(function()
		for _, n in ipairs(nodes) do
			assert(d:bootstrap("127.0.0.1", n:port()))
			assert(n:bootstrap("127.0.0.1", port))
		end
		mbt.sleep(500)
		assert(d:node_count() >= 2)

		-- The session publishes a signed item. Another node finds it.
		local raw = mbt.bencode({ih = string.rep("a", 20)})
		local sig = mbt.ed25519_sign(seed, payload(salt, 1, raw))
		assert(assert(d:publish_mutable{k = pk, sig = sig, seq = 1, raw = raw,
		    salt = salt}) >= 1)
		local it = assert(nodes[4]:search_mutable{k = pk, salt = salt})
		assert(it.seq == 1 and it.raw == raw and it.v.ih == string.rep("a", 20))
		assert(it.k == pk and it.sig == sig and it.salt == salt)
		assert(mbt.ed25519_verify(it.k, it.sig, payload(salt, it.seq, it.raw)))

		-- With seq, only a newer item comes back.
		local old, why_old = nodes[4]:search_mutable{k = pk, salt = salt, seq = 1}
		assert(old == nil and why_old == "not found")
		assert(assert(nodes[4]:search_mutable{k = pk, salt = salt, seq = 0}).seq == 1)
		-- A bad argument raises, and leaves no wait behind.
		raises(function() d:search_mutable{k = pk, seq = -1} end, "seq must be")
		raises(function() d:search_mutable{k = "short"} end, "k must be")
		raises(function() d:publish_mutable{k = "short", sig = sig, seq = 1, raw = raw} end,
		    "k must be")

		-- A node with no key puts the item again, as a seeder does each hour.
		assert(assert(nodes[2]:publish_mutable(it)) >= 1)
		local bad = {k = pk, sig = string.rep("x", 64), seq = 2, raw = raw, salt = salt}
		assert(nodes[2]:publish_mutable(bad) == nil)
		local none, why = d:search_mutable{k = pk, salt = "other"}
		assert(none == nil and why == "not found")

		-- Immutable items come back by the hash of the bencoded value.
		local n, target = d:publish({head = 1})
		assert(n >= 1 and target == mbt.sha1(mbt.bencode({head = 1})))
		assert(assert(nodes[3]:search(target)).v.head == 1)

		-- Waits on the handle end when DHT goes off, and the handle says so.
		-- A silent node keeps each lookup open for a while.
		local function silent()
			assert(d:bootstrap("127.0.0.1", port + 3))
		end
		silent()
		local results = {}
		mbt.spawn(function()
			results.search = {d:search_mutable{k = pk, salt = salt}}
		end)
		mbt.spawn(function()
			results.peers = {d:get_peers(string.rep("ab", 20))}
		end)
		mbt.sleep(10)
		s:disable_dht()
		mbt.sleep(10)
		assert(results.search[1] == nil and results.search[2] == "dht closed")
		assert(results.peers[1] == nil and results.peers[2] == "dht closed")
		raises(function() d:port() end, "dht is off")
		assert(s:dht() == nil)
		d:close()

		-- After enable_dht the same handle works again.
		assert(s:enable_dht())
		assert(s:dht() == d and d:port() == port)
		for _, node in ipairs(nodes) do
			assert(d:bootstrap("127.0.0.1", node:port()))
		end
		silent()

		-- Closing the session ends waits on the handle.
		results = {}
		mbt.spawn(function()
			results.search = {d:search_mutable{k = pk, salt = salt}}
		end)
		mbt.spawn(function()
			results.peers = {d:get_peers(string.rep("ab", 20))}
		end)
		mbt.sleep(10)
		s:close()
		mbt.sleep(10)
		assert(results.search[1] == nil and results.search[2] == "dht closed")
		assert(results.peers[1] == nil and results.peers[2] == "session closed")
		raises(function() d:port() end, "session is closed")
		d:close()

		-- A saved table starts a node with the same id and its nodes.
		local state = assert(nodes[1]:export())
		local again = assert(mbt.dht{state = state})
		assert(again:id() == nodes[1]:id() and again:node_count() >= 1)
		local bad, why = again:import("junk")
		assert(bad == nil and why, why)
		assert(again:import(state))
		again:close()
		local s2 = assert(mbt.session{dir = tmp, port = port + 5, dht = true,
		    dht_bootstrap = false, dht_state = state})
		assert(s2:dht():id() == nodes[1]:id())
		s2:close()

		for _, node in ipairs(nodes) do
			node:close()
		end
		off:close()
	end)

	-- A handle keeps its session alive after the last session reference goes.
	local s2 = assert(mbt.session{dir = tmp, port = port + 2, dht = true,
	    dht_bootstrap = false})
	local h = assert(s2:dht())
	s2 = nil
	collectgarbage()
	collectgarbage()
	assert(h:port() == port + 2)
	h = nil
	collectgarbage()
	collectgarbage()
end

local ok, err = pcall(check)
os.execute("rm -rf " .. tmp)
assert(ok, err)
print("dht_items: ok")
os.exit(0)
