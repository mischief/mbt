-- With wait_ms, a DHT call that finds each lookup slot in use waits for one,
-- first in, first out. Without it, the call fails at once with EBUSY.
local mbt = require("mbt")

local EBUSY = mbt.errno.EBUSY
local key = string.rep("\1", 32)

-- Wait for cond, and fail after ms: an error in a spawned call only prints.
local function wait(cond, ms, what)
	local start = mbt.now_ms()
	while not cond() do
		assert(mbt.now_ms() - start < ms, "timeout: " .. what)
		mbt.sleep(20)
	end
end

-- A node with one slot, and only a node that does not answer: each search
-- holds the slot for node_timeout_ms.
local function node(wait_ms)
	local d = assert(mbt.dht{port = 0, max_lookups = 1, node_timeout_ms = 200,
	    wait_ms = wait_ms})
	assert(d:bootstrap("127.0.0.1", 1))
	return d
end

local function check()
	assert(type(EBUSY) == "number" and mbt.errno.ETIMEDOUT ~= nil)

	mbt.run(function()
		-- No wait: the second call gets EBUSY at once.
		local d <close> = node(nil)
		local first
		mbt.spawn(function() first = {d:search_mutable{k = key}} end)
		local _, _, e = d:search_mutable{k = key}
		assert(e == EBUSY, tostring(e))
		wait(function() return first end, 3000, "first call")
		assert(first[1] == nil and first[2] == "not found")

		-- A wait: three calls run one after the other, in order.
		local w <close> = node(5000)
		local order, done = {}, 0
		for i = 1, 3 do
			mbt.spawn(function()
				local it, why, err = w:search_mutable{k = key}
				assert(it == nil and why == "not found" and err == nil, tostring(err))
				order[#order + 1] = i
				done = done + 1
			end)
		end
		wait(function() return done == 3 end, 5000, "three calls")
		assert(order[1] == 1 and order[2] == 2 and order[3] == 3)

		-- A short wait runs out first: EBUSY.
		local s <close> = node(50)
		mbt.spawn(function() s:search_mutable{k = key} end)
		mbt.sleep(10)
		local _, _, e2 = s:get_peers(string.rep("ab", 20))
		assert(e2 == EBUSY, tostring(e2))

		-- A close ends a wait with an error.
		local c = node(5000)
		mbt.spawn(function() c:search_mutable{k = key} end)
		local closed
		mbt.spawn(function()
			closed = {c:publish{1}}
		end)
		mbt.sleep(50)
		c:close()
		wait(function() return closed end, 3000, "close")
		assert(closed[1] == nil and closed[2] == "dht closed", tostring(closed[2]))

		-- wait_nodes: a count reached, a steady count, or the time runs out.
		local x <close> = assert(mbt.dht{port = 0})
		local y <close> = assert(mbt.dht{port = 0})
		local t0 = mbt.now_ms()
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
