-- Run by embed_test: the module is linked in, and package.cpath is empty.
local mbt = require("mbt")

assert(package.cpath == "" and type(mbt.version) == "string")
local s <close> = assert(mbt.session{port = 0, dht = false, lsd = false})
assert(s:listen_port() > 0)
mbt.run(function() mbt.sleep(20) end)
print("embed: ok, mbt " .. mbt.version)
