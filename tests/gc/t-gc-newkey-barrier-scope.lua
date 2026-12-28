local th = require("threading")
local n = 12000

collectgarbage("collect")
local before = th.gcstats()
local t = {}
for i = 1, n do t["newkey_barrier_" .. i] = i end
local after_insert = th.gcstats()
local insert_ssb = after_insert.worker_ssb_converted - before.worker_ssb_converted
local insert_grey = after_insert.worker_grey_drained - before.worker_grey_drained
assert(insert_ssb < 1024, "fresh-key insert requeued the table via SSB")
assert(insert_grey < 1024, "fresh-key insert rescanned the table")
before = th.gcstats()
collectgarbage("collect")
local after_collect = th.gcstats()
local collect_grey = after_collect.worker_grey_drained - before.worker_grey_drained
assert(collect_grey < 4096, "full GC drained one table traversal per key")
print("insert_ssb=" .. insert_ssb .. " collect_grey=" .. collect_grey)
