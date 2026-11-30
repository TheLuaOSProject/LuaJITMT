local th = require"threading"
local ffi = require"ffi"
local harness = require"thread_harness"
local trace_count = require"jit_harness".trace_count

local nthreads = harness.arg_number(1, "LJ_M7_FFI_SHARED_THREADS", 6)
local iters = harness.arg_number(2, "LJ_M7_FFI_SHARED_ITERS", 24000)

ffi.cdef[[
typedef struct {
  int x;
  int y;
} lj_m7_shared_inner_t;

typedef struct {
  int owner;
  int counter;
  int arr[4];
  _Bool b;
  _Bool bf:1;
  unsigned int nibble:3;
  lj_m7_shared_inner_t inner;
} lj_m7_shared_outer_t;
typedef struct {
  unsigned int low:7, middle:9, high:16;
} lj_m7_split_bits_t;
]]

local shared = ffi.new("lj_m7_shared_outer_t")
local outer_ct = ffi.typeof("lj_m7_shared_outer_t")
local keepalive = { shared }

local function trace_field_rw(obj, n)
  local total = 0
  for i = 1, n do
    obj.owner = i % 17
    obj.counter = i
    obj.arr[i % 4] = i + 10
    obj.inner.x = obj.owner
    obj.inner.y = obj.counter
    total = total + obj.owner + obj.counter + obj.arr[i % 4] +
	    obj.inner.x + obj.inner.y
  end
  return total
end

-- A cast allocates a pointer box in this trace without allocating its pointee.
-- Call the actual base metamethod to exercise its fast-function recorder as
-- well as the ordinary bytecode metamethod lookup covered by trace_field_rw.
local function trace_bitfield(cast, ptrct, put, bytes, n)
  for i = 1, n do
    local alias = cast(ptrct, bytes)
    put(alias, "low", i % 128)
  end
end

local function trace_owned_cnew(n)
  local total = 0
  for i = 1, n do
    local obj = outer_ct()
    obj.owner = i
    obj.counter = i + 1
    total = total + obj.owner + obj.counter
  end
  return total
end

local new = ffi.new
local function allocate_outer(n)
  local last
  for _ = 1, n do last = new(outer_ct) end
  return last
end

if jit.status() then
  jit.flush()
  jit.opt.start("hotloop=1", "hotexit=1")
  assert(trace_field_rw(shared, 80) > 0)
  assert(trace_count(200) > 0,
	 "single-thread cdata field load/store loop should trace")

  local probe = ffi.new("lj_m7_split_bits_t")
  local bytes = ffi.cast("uint8_t *", probe)
  local ptrct = ffi.typeof("lj_m7_split_bits_t *")
  local put = debug.getmetatable(probe).__newindex
  probe.middle, probe.high = 301, 54321
  jit.flush()
  trace_bitfield(ffi.cast, ptrct, put, bytes, 199)
  assert(trace_count(200) > 0 and probe.low == 71)
  assert(probe.middle == 301 and probe.high == 54321)

  local ready, release = harness.channels(1)
  local worker = th.spawn(function(ready_ch, release_ch)
    ready_ch:send("ready")
    local token, ok = release_ch:recv(10)
    assert(ok == true and token == "go")
    return true
  end, ready, release)

  harness.wait_ready(ready, 1)
  jit.flush()
  jit.opt.start("hotloop=1", "hotexit=1")
  assert(trace_field_rw(shared, 80) > 0)
  assert(trace_count(200) == 0,
	 "active-MT cdata field load/store loop must stay interpreted")

  jit.flush()
  trace_bitfield(ffi.cast, ptrct, put, bytes, 200)
  assert(trace_count(200) == 0 and probe.low == 72,
         "shared pointee bitfields must use the atomic interpreter path")
  assert(probe.middle == 301 and probe.high == 54321)

  assert(trace_owned_cnew(80) == 6560)
  jit.flush()
  jit.opt.start("hotloop=1", "hotexit=1", "-sink")
  local last = allocate_outer(80)
  assert(trace_count(200) > 0,
	 "active-MT trace-owned cdata allocation loop should trace")
  assert(last.owner == 0 and last.counter == 0)
  last.owner, last.counter = 80, 81
  collectgarbage("collect")
  assert(last.owner == 80 and last.counter == 81)
  harness.release_start(release, 1)
  harness.join_all({ worker })

  -- mt_active is intentionally sticky after the first worker exits. Existing
  -- cdata recorded in this one-thread gap would survive the next activation,
  -- because only the first activation flushes pre-MT traces.
  jit.flush()
  jit.opt.start("hotloop=1", "hotexit=1")
  assert(trace_field_rw(shared, 80) > 0)
  assert(trace_count(200) == 0,
	 "shared cdata must stay interpreted between worker generations")
end

local function assert_domain(obj, max_threads, max_iters)
  local owner = tonumber(obj.owner)
  local counter = tonumber(obj.counter)
  assert(owner >= 0 and owner <= max_threads, "owner left writer domain")
  assert(counter >= 0 and counter <= max_iters, "counter left writer domain")

  for i = 0, 3 do
    local v = tonumber(obj.arr[i])
    assert(v >= 0 and v <= max_threads * 100000 + max_iters,
	   "array field left writer domain")
  end

  assert(type(obj.b) == "boolean", "bool field produced non-boolean")
  assert(type(obj.bf) == "boolean", "bitfield bool produced non-boolean")
  local nibble = tonumber(obj.nibble)
  assert(nibble >= 0 and nibble < 8, "nibble bitfield left domain")

  local ix = tonumber(obj.inner.x)
  local iy = tonumber(obj.inner.y)
  assert(ix >= 0 and ix <= max_threads, "inner.x left writer domain")
  assert(iy >= 0 and iy <= max_iters, "inner.y left writer domain")
end

local ready, start = harness.channels(nthreads)
local workers = {}

for tid = 1, nthreads do
  workers[tid] = th.spawn(function(obj, ready_ch, start_ch, id, count, total)
    ready_ch:send(id)
    local token, ok = start_ch:recv(10)
    assert(ok == true and token == "go")

    for i = 1, count do
      obj.owner = id
      obj.counter = i
      obj.arr[(i + id) % 4] = id * 100000 + i
      obj.b = ((i + id) % 2) == 0
      obj.bf = (i % 2) == 1
      obj.nibble = (i + id) % 8
      obj.inner.x = id
      obj.inner.y = i

      if i % 17 == 0 then
	assert_domain(obj, total, count)
      end
      if i % 257 == 0 then
	collectgarbage("step")
      end
    end

    return true
  end, shared, ready, start, tid, iters, nthreads)
end

harness.wait_ready(ready, nthreads)
harness.release_start(start, nthreads)
harness.join_all(workers, 180)
assert_domain(shared, nthreads, iters)

shared.owner = 1
shared.counter = iters
shared.arr[0] = 11
shared.arr[1] = 22
shared.arr[2] = 33
shared.arr[3] = 44
shared.b = true
shared.bf = false
shared.nibble = 7
shared.inner.x = 1
shared.inner.y = iters

harness.fullgc(3)
assert(keepalive[1] == shared)
assert(shared.owner == 1)
assert(shared.counter == iters)
assert(shared.arr[0] == 11 and shared.arr[1] == 22)
assert(shared.arr[2] == 33 and shared.arr[3] == 44)
assert(shared.b == true and shared.bf == false and shared.nibble == 7)
assert(shared.inner.x == 1 and shared.inner.y == iters)

-- Distinct bitfield writers must retain the other fields in their container.
ffi.cdef[[
typedef struct __attribute__((packed)) {
  uint8_t before;
  uint64_t bits;
  double fp;
  uint16_t half;
  int *ptr;
  uint8_t after;
} lj_m7_packed_scalar_t;
typedef struct __attribute__((packed)) {
  uint16_t low:9, high:7;
} lj_m7_packed_bits_t;
typedef struct { unsigned int all:32; } lj_m7_full_bits_t;
typedef struct { volatile unsigned int v; volatile unsigned int bits:5; } lj_m7_volatile_t;
]]
local packed = ffi.new("lj_m7_packed_scalar_t")
local backing = ffi.new("int[1]", -91)
packed.before, packed.after = 165, 90
packed.bits = 0xfedcba9876543210ULL
packed.fp, packed.half, packed.ptr = -3.125, 59991, backing
assert(ffi.offsetof("lj_m7_packed_scalar_t", "bits") == 1)
assert(packed.bits == 0xfedcba9876543210ULL and packed.fp == -3.125)
assert(packed.half == 59991 and packed.ptr == backing and packed.ptr[0] == -91)
assert(packed.before == 165 and packed.after == 90)
local bytes = ffi.new("uint8_t[4]", {0xa6, 0, 0, 0xe3})
local packed_bits = ffi.cast("lj_m7_packed_bits_t *", bytes + 1)
assert(ffi.sizeof("lj_m7_packed_bits_t") == 2)
for i = 1, 512 do
  packed_bits.low, packed_bits.high = i % 512, i % 128
  assert(packed_bits.low == i % 512 and packed_bits.high == i % 128)
  assert(bytes[0] == 0xa6 and bytes[3] == 0xe3)
end
local full = ffi.new("lj_m7_full_bits_t")
full.all = 0xfedcba98
assert(full.all == 0xfedcba98)

local vol = ffi.new("lj_m7_volatile_t")
vol.v, vol.bits = 0xfeed9abc, 23
assert(vol.v == 0xfeed9abc and vol.bits == 23)

local split = ffi.new("lj_m7_split_bits_t")
local gates, begin = harness.channels(3)
local writers, names, moduli = {}, {"low", "middle", "high"}, {128, 512, 65536}
for i, name in ipairs(names) do
  writers[i] = th.spawn(function(t, field, modulus, ready_ch, go_ch)
    assert(ready_ch:send(true, 10) and go_ch:recv(10))
    for n = 1, 8192 do
      local value = n % modulus
      t[field] = value
      assert(t[field] == value, "lost independent bitfield update")
    end
    return true
  end, split, name, moduli[i], gates, begin)
end
harness.wait_ready(gates, 3)
harness.release_start(begin, 3)
harness.join_all(writers, 30)
for i, name in ipairs(names) do assert(split[name] == 8192 % moduli[i]) end

print(("t-ffi-cdata-shared-hammer OK: %d threads, %d iterations"):format(
  nthreads, iters))
