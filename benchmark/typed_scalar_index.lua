local clock = require("clock")
local foreign = require("ffi")
local messagepack = require("msgpack")
box.cfg{wal_mode = "none", log_level = 1}
local count = tonumber(arg[1])
local space = box.schema.space.create("members", {engine = "memtx", temporary = true})
local grid = arg[4] == "grid"
local parts = grid and {{1, "integer"}, {2, "integer"}} or {{1, "scalar"}}
local primary = space:create_index("name", {type = arg[3], parts = parts})
if not grid then
    local floating = foreign.new("double", 3)
    assert(messagepack.encode(floating):byte(1) == 203)
    space:insert({"3", 0})
    space:insert({3, 1})
    space:insert({true, 2})
    space:insert({1, 3})
    assert(space:count() == 4)
    local match = primary:get({floating})
    io.stderr:write("Tarantool ", arg[3], " float64(3) matches integer(3) = ", tostring(match ~= nil), "\n")
    space:truncate()
end
local keys = {}
local columns = {0, -1, -2, 1}
for index = 0, count - 1 do
    if grid then
        local row, column = math.floor(index / 4) + 1, columns[index % 4 + 1]
        keys[index] = {row, column}
        space:insert({row, column, index})
    else
        local number = 1000000000 + math.floor(index / 2)
        local member = index % 2 == 0 and tostring(number) or number
        keys[index] = {member}
        space:insert({member, index})
    end
end
assert(space:count() == count)
local file = assert(io.open(arg[2], "rb"))
local bytes = file:read("*all")
file:close()
local order = foreign.cast("const uint32_t *", bytes)
local field = #parts + 1
local function check(index)
    assert(primary:get(keys[index])[field] == index)
end
for index = 0, math.max(count, 4096) - 1 do check(index % count) end
local operations = #bytes / 4
local start = clock.monotonic64()
for index = 0, operations - 1 do check(order[index]) end
local elapsed = tonumber(clock.monotonic64() - start)
print(string.format("lookup,%d,%d", operations, elapsed))
os.exit(0)
