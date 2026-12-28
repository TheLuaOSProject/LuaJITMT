local suites = {
  "m0",
  "m2_arena",
  "m3_gc",
  "m4_threading",
  "m5_aggregate",
  "m5_arm64",
  "m5_arm64_capi",
  "m5_arm64_isnext",
  "m5_arm64_meta",
  "m5_arm64_pcall_anchor",
  "m5_arm64_safepoint",
  "m5_fixtures",
  "m5_publication",
  "m5_runtime",
  "m5_tables",
  "m5_x64",
  "m6_jit",
  "m7_ffi",
  "m8_weak",
  "m9_m10_gc",
  "release"
}

local tests = {}

local function add(test)
  assert(type(test.name) == "string" and test.name ~= "", "test needs a name")
  assert(type(test.run) == "function", test.name .. " needs a run function")
  assert(tests[test.name] == nil, "duplicate test: " .. test.name)
  tests[test.name] = test
end

local function validate_deps(test)
  local deps = test.deps
  if deps == nil then return end
  assert(type(deps) == "table", test.name .. " deps must be a table")
  local seen = {}
  for i = 1, #deps do
    local dep = deps[i]
    assert(type(dep) == "string" and dep ~= "",
           test.name .. " dependency " .. i .. " must be a name")
    assert(dep ~= test.name, test.name .. " cannot depend on itself")
    assert(not seen[dep], test.name .. " has duplicate dependency: " .. dep)
    seen[dep] = true
    assert(tests[dep] ~= nil,
           test.name .. " depends on unknown test: " .. dep)
  end
end

for _, name in ipairs(suites) do
  require(name)(add)
end

for _, test in pairs(tests) do
  validate_deps(test)
end

return tests
