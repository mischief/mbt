-- DHT calls do not wait for a lookup slot: each call starts its own lookup.
-- get_peers takes a timeout, and with announce, says how many nodes it told.
local mbt = require("mbt")

local key = string.rep("\1", 32)
local ih = string.rep("ab", 20)

-- Wait for cond, and fail after ms: an error in a spawned call only prints.
local function wait(cond, ms, what)
	local start = mbt.now_ms()
	while not cond() do
		assert(mbt.now_ms() - start < ms, "timeout: " .. what)
		mbt.sleep(20)
	end
end

-- A node that knows only a node that does not answer: each lookup lasts
-- node_timeout_ms.
local function node(timeout_ms)
	local d = assert(mbt.dht{port = 0, node_timeout_ms = timeout_ms})
	assert(d:bootstrap("127.0.0.1", 1))
	return d
end

local function check()
	mbt.run(function()
		-- Five calls run at once.
		local d <close> = node(200)
		local done = 0
		for _ = 1, 5 do
			mbt.spawn(function()
				local it, why, err = d:search_mutable{k = key}
				assert(it == nil and why == "not found" and err == nil, tostring(err))
				done = done + 1
			end)
		end
		local t0 = mbt.now_ms()
		wait(function() return done == 5 end, 3000, "five calls")
		assert(mbt.now_ms() - t0 < 1500, "calls ran one after the other")

		-- timeout_ms ends a lookup that waits on a slow node.
		local slow <close> = node(5000)
		t0 = mbt.now_ms()
		local peers = assert(slow:get_peers(ih, {timeout_ms = 100}))
		assert(#peers == 0 and mbt.now_ms() - t0 < 2000)
		assert(not pcall(slow.get_peers, slow, ih, {timeout_ms = -1}))
		assert(not pcall(slow.get_peers, slow, ih, {announce = 0}))

		-- announce: the second value is the number of nodes told.
		local a <close> = assert(mbt.dht{port = 0})
		local b <close> = assert(mbt.dht{port = 0})
		assert(a:bootstrap("127.0.0.1", b:port()))
		assert(a:wait_nodes(1, 3000) >= 1)
		local list, told = a:get_peers(ih, {announce = 7777})
		assert(list and told >= 1, tostring(told))
		-- b took the announce. A third node finds the peer there.
		local again = assert(mbt.dht{port = 0})
		assert(again:bootstrap("127.0.0.1", b:port()))
		assert(again:wait_nodes(1, 3000) >= 1)
		local found = assert(again:get_peers(ih, {background = true}))
		local seen = false
		for _, p in ipairs(found) do seen = seen or p.port == 7777 end
		assert(seen, "announce reached no node")
		again:close()

		-- A close ends a running call with an error.
		local c = node(5000)
		local closed
		mbt.spawn(function() closed = {c:get_peers(ih)} end)
		mbt.sleep(50)
		c:close()
		wait(function() return closed end, 3000, "close")
		assert(closed[1] == nil and closed[2] == "dht closed", tostring(closed[2]))

		-- wait_nodes: a count reached, a steady count, or the time runs out.
		local x <close> = assert(mbt.dht{port = 0})
		local y <close> = assert(mbt.dht{port = 0})
		t0 = mbt.now_ms()
		assert(x:wait_nodes(1, 200) == 0 and mbt.now_ms() - t0 >= 200)
		assert(x:bootstrap("127.0.0.1", y:port()))
		assert(x:wait_nodes(1, 3000) >= 1)
		t0 = mbt.now_ms()
		assert(x:wait_nodes(16, 5000, 200) >= 1 and mbt.now_ms() - t0 < 2000)
		assert(not pcall(x.wait_nodes, x, "1", 10))
	end)
end

check()
os.exit(0)
