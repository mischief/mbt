-- mbt.log{level, fn, debug}: the function gets each message from the event
-- loop, never from inside a libmbt call, and the level filters in C.
local mbt = require("mbt")

local tmp = os.tmpname()
os.remove(tmp)
assert(os.execute("mkdir -p " .. tmp))

local got = {}
local function sink(level, comp, msg)
	got[#got + 1] = {level = level, comp = comp, msg = msg}
end

local function find(pat, level)
	for _, m in ipairs(got) do
		if m.msg:find(pat) and (level == nil or m.level == level) then
			return m
		end
	end
end

local function count(level)
	local n = 0
	for _, m in ipairs(got) do
		n = n + (m.level == level and 1 or 0)
	end
	return n
end

local function session()
	return assert(mbt.session{dir = tmp, port = 0, dht = false, lsd = false})
end

mbt.run(function()
	-- Info: the listen message comes later, from the loop.
	mbt.log{level = "info", fn = sink}
	local s <close> = session()
	assert(#got == 0, "the function ran under a libmbt call")
	mbt.sleep(50)
	local m = find("TCP listening on port", "info")
	assert(m and m.comp == "session", "no listen message")

	-- Warn: the info message does not come.
	got = {}
	mbt.log{level = "warn", fn = sink}
	local s2 <close> = session()
	mbt.sleep(50)
	assert(not find("listening"), "info passed the warn level")

	-- A debug list adds debug messages of its components only.
	got = {}
	mbt.log{level = "warn", fn = sink, debug = {"session"}}
	local s3 <close> = session()
	local s3b <close> = session()
	local hex = string.rep("ab", 20)
	local t = assert(s3:add_infohash(hex))
	assert(s3b:add_infohash(hex))
	assert(t:add_peer("127.0.0.1", s3b:listen_port()))
	local start = mbt.now_ms()
	while not find("connected to", "debug") and mbt.now_ms() - start < 3000 do
		mbt.sleep(20)
	end
	assert(find("connected to", "debug"), "no debug message")
	assert(count("info") == 0)
	for _, x in ipairs(got) do
		assert(x.level ~= "debug" or x.comp == "session", x.comp)
	end

	-- A refused dial is a debug message, not a warning.
	got = {}
	mbt.log{level = "warn", fn = sink, debug = {"session"}}
	local tcp <close> = assert(mbt.session{dir = tmp, port = 0, dht = false, lsd = false,
	    utp = false})
	assert(assert(tcp:add_infohash(string.rep("cd", 20))):add_peer("127.0.0.1", 1))
	start = mbt.now_ms()
	while not find("127.0.0.1:1 failed") and mbt.now_ms() - start < 3000 do
		mbt.sleep(20)
	end
	assert(find("127.0.0.1:1 failed", "debug"), "no debug message for the dial")
	assert(count("warn") == 0, "a warning for a refused dial")

	-- An error in the function does not stop the next messages.
	local calls = 0
	mbt.log{level = "info", fn = function(...)
		calls = calls + 1
		if calls == 1 then error("boom") end
		sink(...)
	end}
	got = {}
	local s4 <close> = session()
	local s5 <close> = session()
	mbt.sleep(50)
	assert(calls > 1 and #got == calls - 1)

	-- A web seed that refuses: one warning, and the text in t:webseeds().
	got = {}
	mbt.log{level = "warn", fn = sink}
	local file = tmp .. "/ws/data.bin"
	assert(os.execute("mkdir -p " .. tmp .. "/ws " .. tmp .. "/empty"))
	local fh = assert(io.open(file, "wb"))
	fh:write(string.rep("w", 40000))
	fh:close()
	local tor = assert(mbt.create(file, {piece_length = 16384}))
	local ws <close> = assert(mbt.session{dir = tmp .. "/empty", port = 0, dht = false,
	    lsd = false, webseed = {mode = "always", retry_min_ms = 20}})
	local wt = assert(ws:add_torrent_buf(tor))
	assert(wt:add_webseed("http://127.0.0.1:1/data.bin"))
	local w
	start = mbt.now_ms()
	repeat
		mbt.sleep(20)
		w = wt:webseeds()[1]
	until w.failures >= 2 or mbt.now_ms() - start > 5000
	assert(w.url == "http://127.0.0.1:1/data.bin" and w.failures >= 2, w.failures)
	assert(type(w.error) == "string" and #w.error > 0)
	mbt.sleep(20)
	local warns = 0
	for _, x in ipairs(got) do
		if x.msg:find("web seed http://127.0.0.1:1/data.bin", 1, true) then
			assert(x.level == "warn" and x.comp == "torrent")
			warns = warns + 1
		end
	end
	assert(warns == 1, warns)

	-- false stops it.
	mbt.log(false)
	got = {}
	local s6 <close> = session()
	mbt.sleep(50)
	assert(#got == 0)
end)

os.execute("rm -rf " .. tmp)
print("log: ok")
