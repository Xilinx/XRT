# ELF Representation Migration: XRT → AIEBU

## Background

`xrt::elf` is a first-class XRT object exposing ELF-based AI Engine binaries
to users.  Its internal implementation (`elf_impl`, `elf_int.h`, `xrt_elf.cpp`)
owns an `ELFIO::elfio` object and does all ELF parsing directly in XRT.  AIEBU
already owns a copy of ELFIO and has ELF *writing* infrastructure; it is the
natural owner of all ELF knowledge long-term.

This spec describes the phased migration from "XRT owns the ELF representation"
to "AIEBU owns the ELF representation and XRT wraps it."

### Terms

**Group, group index (`grp_idx`), control-code id (`ctrl_code_id`).**  An ELF can
hold several independent sets of control code, called groups, typically one per
kernel instance (`kernel:instance`).  Each group has its own sections (control
text, control packets, preemption buffers) and its own relocations, and every
section belongs to exactly one group.  The group index identifies a group.
AIEBU calls it `grp_idx` in places and XRT calls it `ctrl_code_id`; they are the
same number.

- Get it from a kernel name with `aiebu::elf::get_ctrlcode_id("kernel:instance")`.
  A bare kernel name works when the kernel has a single instance.
- Older ELFs without `.group` sections hold one anonymous control code.  Its index
  is the constant `UINT32_MAX` (`no_ctrl_code_id` in XRT), obtained by passing an
  empty name.
- Relocations are filed per group, so the same argument name in two groups is two
  different relocations.  An `aiebu::patch_context` is built for one group and
  sees only that group's relocations.
- It is not an argument's *position* (`arg_index`), which is that argument's place
  in the kernel's argument list and is only a fallback way to find a relocation.

---

## Guiding Principles

- **Zero public ABI impact** — `xrt::elf` and its nested types are unchanged
  throughout all phases.
- **`elf_impl` stays** — it is too widely referenced inside XRT to remove in
  phase 1; it becomes a thin delegation shell rather than the ELF parsing core.
- **No ELFIO use in XRT source** is the measurable exit criterion for phase 1: no
  XRT code includes an ELFIO header.  The bundled ELFIO submodule stays only
  because it also provides ARIO, which `core/common/archive.cpp` uses (see
  Step 1.4).
- **Incremental** — each step compiles and passes tests independently.

---

## Phase 1 — Eliminate ELFIO from XRT

**Goal:** `#include <elfio/elfio.hpp>` appears nowhere in XRT source. `elf_impl`
delegates all ELF operations to an `aiebu::elf` object. `xrt::elf` public API
is unchanged.

### Step 1.1 — Add `aiebu::elf` reader to AIEBU

**Where:** AIEBU repo (`aiebu/src/cpp/include/aiebu/elf.h` +
`aiebu/src/cpp/elf/elf_reader.cpp`)

AIEBU currently has only ELF *writers*. This step adds a read-side class.
The API must be sufficient to replace every `m_elfio` call site in
`elf_impl`.

**Required `aiebu::elf` API (phase 1 scope only):**

```cpp
namespace aiebu {

class elf {
public:
  // Construction — mirrors xrt::elf constructors
  explicit elf(const std::string& filename);
  explicit elf(std::istream&);
  elf(const void* data, size_t size);
  explicit elf(std::string_view data);

  // ---- Platform identity ----

  // Canonical source for AIE platform identification.
  // Replaces both xrt::elf::platform and the aiebu::osabi_* constants.
  // Values match ELF e_ident[EI_OSABI].
  enum class platform : uint8_t {
    aie2p         = 69,
    aie2ps_legacy = 70,
    aie2ps        = 64,
    aie4          = 75,
    aie4a         = 86,
    aie4z         = 105
  };
  platform get_platform() const;
  uint8_t  get_os_abi() const;   // raw byte, for cases that need it

  // ABI version encoded in e_ident[EI_ABIVERSION]
  // Returns (major, minor): upper nibble = major, lower nibble = minor
  std::pair<uint8_t, uint8_t> get_abi_version() const;

  // ---- Shape queries ----
  bool is_full_elf() const;    // has .ctrltext — can replace xclbin
  bool is_group_elf() const;   // uses .group sections (version-dependent)

  // ---- Metadata embedded in the ELF ----
  std::array<uint8_t, 16> get_cfg_uuid() const;
  uint32_t                get_partition_size() const;

  // ---- Kernel metadata (semantic, not section-walking) ----
  struct arg {
    std::string name;
    std::string data_type;
    uint32_t    index;
  };
  struct kernel {
    std::string              name;
    std::vector<arg>         args;
    std::vector<std::string> instances;
  };
  std::vector<kernel> get_kernels() const;

  // ---- Section access ----

  // Named access for sections AIEBU does not model explicitly.
  // Backing memory is owned by this elf object — span valid for
  // the lifetime of the elf.
  std::span<const std::byte> get_section(std::string_view name) const;

  // Serialise the ELF to a stream (replaces elfio.save() call sites
  // in xdp elf_helper.cpp and xrt_kernel.cpp AIEDebug).
  void save(std::ostream&) const;

  // ---- Patch-point access (transitional — see Phase 2) ----

  // Schema values match the addend encoding used in the .rela sections.
  enum class patch_schema : uint32_t { scaler_32, offset_64 /* ... */ };

  // buf_type identifies which section a patch point targets.
  // Values and names mirror xrt_core::elf_patcher::buf_type — they are
  // kept in sync until elf_patcher.h is retired in Phase 2.
  enum class buf_type : uint32_t {
    ctrltext = 0, ctrldata = 1, preempt_save = 2,
    preempt_restore = 3, pdi = 4, ctrlpkt_pm = 5,
    pad = 6, dump = 7, ctrlpkt = 8
  };

  struct patch_point {
    std::string  arg_name;
    patch_schema schema;
    buf_type     target_buf;
    uint64_t     section_offset;
    uint64_t     base_bo_offset;  // upper bits of rela addend
  };

  // Returns all relocation-based patch points in the ELF.
  // Grouped by ctrl-code-id (group index / UINT32_MAX for legacy ELFs).
  // This method is TRANSITIONAL — it exists only while patching lives in XRT.
  // It will be removed in Phase 2 when patching moves to AIEBU.
  std::map<uint32_t, std::map<std::string, std::vector<patch_point>>>
  get_patch_points() const;

  // ---- Group / ctrl-code navigation ----

  // Maps needed by elf_impl to preserve its existing internal structure
  // during the transition.  These are intentionally low-level; they will
  // be absorbed into AIEBU's own data model in a later phase.
  std::map<uint32_t, uint32_t>              get_section_to_group_map() const;
  std::map<uint32_t, std::vector<uint32_t>> get_group_to_sections_map() const;
  std::map<std::string, uint32_t>           get_kernel_name_to_id_map() const;

  // Ctrl-code id for a named kernel/subkernel (UINT32_MAX = legacy)
  uint32_t get_ctrlcode_id(const std::string& name) const;

  // PDI symbol lookup (AIE gen2 only)
  // Returns empty span if symbol not found.
  std::span<const std::byte> get_pdi(const std::string& symbol_name) const;

  // Preemption control-packet dynamic symbol set (AIE gen2 only)
  std::set<std::string> get_ctrlpkt_pm_dynsyms() const;

  // Per-symbol preemption ctrl-pkt buffer (AIE gen2 only)
  // Span lifetime tied to this elf object.
  std::span<const std::byte>
  get_ctrlpkt_pm_buf(const std::string& symbol_name) const;
};

} // namespace aiebu
```

**Notes on this API:**
- `save()` replaces the two `elfio_ref.save(ss)` call sites in
  `xdp/profile/plugin/aie_dtrace/ve2/elf_helper.cpp` and
  `xdp/profile/plugin/aie_profile/ve2/elf_helper.cpp` without exposing the
  raw `ELFIO::elfio`.
- `get_patch_points()` is explicitly transitional (see comment above).  It
  encodes the same information currently derived from `.rela` + `.symtab`
  sections in `xrt_elf.cpp`, but using AIEBU-owned types so `elf_impl` no
  longer needs ELFIO at the call site.
- The group / ctrl-code maps are low-level scaffolding to keep `elf_impl`'s
  existing internal structure intact during phase 1.  They will be hidden
  behind a higher-level API in a later phase.

**Exit criterion:** `aiebu::elf` builds, parses an AIE ELF, and its unit tests
cover all getter methods.

#### Implementation notes (step 1.1)

**Files:** `aiebu/src/cpp/include/aiebu/elf.h`,
`aiebu/src/cpp/elf/elf_reader.cpp`, `aiebu/src/cpp/CMakeLists.txt`

**Internal structure — base + subclass pattern:**  
The implementation uses a non-public `elf_reader` abstract base with two
concrete subclasses: `elf_reader_aie2p` (AIE2P / gen2) and
`elf_reader_gen2plus` (AIE2PS, AIE4 family).  This mirrors XRT's
`elf_impl` / `elf_aie_gen2` / `elf_aie_gen2_plus` hierarchy.  `aiebu::elf`
holds a `unique_ptr<elf_reader>` and delegates all calls to it.

**API additions vs. spec:**

- `get_ctrl_scratch_pad_mem_size() const → size_t` — added as a public
  getter.  The value was parsed from `.dynsym` in XRT but only surfaced
  inside `module_config_aie_gen2`.  Exposing it here avoids re-parsing
  in Step 1.2.

- `elf::arg` has an extra `bool is_global` field beyond the spec's
  `{name, data_type, index}`.  This mirrors the `argtype::global` flag in
  XRT's `kernel_argument` and is needed for Step 1.2 to reconstruct the
  XRT `xarg` without re-parsing.

**API deviations vs. spec:**

- `patch_schema` enumerator spelling: spec says `scaler_32` / `offset_64`;
  implementation uses `scalar_32bit` / `offset_64bit` to match
  `xrt_core::elf_patcher::symbol_type` names exactly.  The underlying
  integer values are the same.

- `patch_point` has an extra `uint32_t mask` field (register-value mask for
  `scalar_32bit` patches, zero otherwise).  Needed to carry the `st_size`
  field from the `.dynsym` entry that XRT uses when constructing
  `patch_config`.

- `buf_type` has an extra enumerator `buf_type_count` used as a
  sentinel during gen2plus patcher init.

**Internal additions not in spec:**

- `detect_platform()` — validates the OS/ABI byte and throws on unknown
  values.  XRT's factory did a bare `static_cast` without validation.

- `resolve_ctrlcode_id(lambda)` on the base class — refactors the
  duplicated `get_ctrlcode_id` body from XRT's two derived classes into one
  parameterised helper.

- `section_buf` (internal) — a stripped-down version of XRT's `buf`:
  retains `append`, `pad_to`, `size`, `copy_to`.  The `to_bytes()`
  materialisation helper is intentionally omitted (see memory note below).

**PDI / ctrlpkt_pm API — size+copy instead of span:**  
The spec showed `get_pdi()` / `get_ctrlpkt_pm_buf()` returning
`span<const std::byte>`.  The implementation instead exposes size+copy
pairs (`get_pdi_size` / `copy_pdi` and `get_ctrlpkt_pm_buf_size` /
`copy_ctrlpkt_pm_buf`).  Every caller in `xrt_module.cpp` allocates a BO
of the reported size and immediately copies into it; a `span` would have
required an intermediate heap allocation to coalesce the multi-view
`section_buf` into contiguous memory before the copy.  The size+copy API
eliminates that allocation: `copy_to()` streams directly from ELFIO memory
into the BO mapping.  Consequently `m_byte_cache` and `materialise()` are
absent from the implementation entirely.

**Memory footprint — identical to XRT:**  
- All section buffer maps use zero-copy `string_view`s into ELFIO memory,
  exactly as XRT's `buf` does.
- Custom sections are stored as zero-copy spans into ELFIO memory (same as
  XRT's `parse_custom_sections`).
- `get_section()` returns a direct span into ELFIO memory; no copy is made.
- PDI and ctrlpkt_pm data is copied once, directly into the caller-supplied
  BO mapping via `copy_to()`; no intermediate buffer exists.

**Parsing fidelity:**  
All section-parsing logic (`init_legacy_section_maps`,
`parse_single_group_section`, `parse_sections`, both `.rela.dyn` walkers,
`init_column_ctrlcode`) is a direct port from XRT with no behavioural
changes.  The addend-decode constants (`addend_shift`, `addend_mask`,
`schema_mask`) and the key-string format for patch-point lookup are
intentionally identical to `xrt_core::elf_patcher` so Step 1.2 can consume
`get_patch_points()` without changing `xrt_module.cpp`.

---

### Step 1.2 — Replace `ELFIO::elfio m_elfio` in `elf_impl` with `aiebu::elf`

**Where:** `elf_int.h`, `xrt_elf.cpp`

Replace the protected member:

```cpp
// before
ELFIO::elfio m_elfio;

// after
aiebu::elf m_elf;
```

Change the `elf_impl` constructor from taking `ELFIO::elfio&&` to taking
`aiebu::elf&&`:

```cpp
// before
elf_impl(ELFIO::elfio&& elfio, elf::platform platform, std::string path);

// after
elf_impl(aiebu::elf&& elf, std::string path);
// platform is now derived from m_elf.get_platform()
```

The four `xrt::elf` constructors in `xrt_elf.cpp` currently construct an
`ELFIO::elfio`, detect the platform, then call `make_elf_impl(elfio, platform,
path)`.  They instead construct an `aiebu::elf`, then call
`make_elf_impl(aiebu_elf, path)`.

All methods on `elf_impl` that currently access `m_elfio` are rewritten to
call the corresponding `aiebu::elf` accessor.  For example:

| Before | After |
|--------|-------|
| `m_elfio.get_os_abi()` | `m_elf.get_os_abi()` |
| `m_elfio.sections[...]->get_data()` | `m_elf.get_section(name)` |
| `m_elfio.get_os_abi()` in `get_elfio()` | removed — see Step 1.3 |
| `parse_sections()` body | replaced by calls to `m_elf.get_*_map()` |

**`parse_sections()` and group/kernel maps:**  
`parse_sections()` currently walks `m_elfio.sections` to build the group maps,
kernel maps, and custom section map.  After this step it is replaced by three
direct assignments from `aiebu::elf`:

```cpp
m_section_to_group_map   = m_elf.get_section_to_group_map();
m_group_to_sections_map  = m_elf.get_group_to_sections_map();
m_kernel_name_to_id_map  = m_elf.get_kernel_name_to_id_map();
```

`m_kernels` is populated from `m_elf.get_kernels()`, translating each
`aiebu::elf::kernel` (plain struct with `name`, `args`, `instances`) into the
existing `xrt::elf::kernel` pimpl objects.  The `aiebu::elf::arg::is_global`
field drives the `xrt::xarg::argtype` discriminant without re-parsing.

`m_custom_section_map` is populated by iterating `m_elf.get_section()` for
each key already known to `elf_impl`; alternatively, the map can be dropped
from `elf_impl` entirely and `get_custom_section()` can delegate to
`m_elf.get_section()` directly.

`m_kernel_args_map`, `m_kernel_to_subkernels_map`, and all the private parsing
helpers (`get_symbol_from_symtab`, `get_kernel_subkernel_from_symtab`,
`init_legacy_section_maps`, `parse_single_group_section`,
`parse_custom_sections`, `finalize_kernels`) are removed from `elf_impl` —
this logic now lives exclusively in `aiebu::elf`.

**`m_arg2patcher` — translation from `aiebu::elf::get_patch_points()`:**  
The patcher table is the most important member to get right because
`get_patcher_configs()` is called at `module_run` construction and
`m_patcher_configs` is used on every `set_arg_value()` call on the hot path.
The structure of `m_arg2patcher` is unchanged — it remains a
`map<ctrl_code_id, map<key_string, patcher_config>>` owned by `elf_impl` with
`module_run` holding a raw `const*` pointer into it.  Only the population
changes: instead of the `.rela.dyn` walking loop, `initialize_arg_patchers()`
translates from `m_elf.get_patch_points()`:

```cpp
for (const auto& [grp_idx, key_map] : m_elf.get_patch_points()) {
  for (const auto& [key, pts] : key_map) {
    std::vector<patch_config> configs;
    for (const auto& pp : pts)
      configs.push_back({pp.section_offset, pp.base_bo_offset, pp.mask});
    m_arg2patcher[grp_idx].emplace(
      key,
      patcher_config{static_cast<patcher_symbol_type>(pp.schema), configs,
                     static_cast<patcher_buf_type>(pp.target_buf)});
  }
}
```

The key-string format and the `patcher_config` / `patch_config` field layout
are intentionally identical to what the old parsing code produced (verified
during step 1.1 implementation), so `module_run`'s hot-path map lookup and
`symbol_patcher::patch_symbol()` are completely unchanged.

**Critical path — no runtime impact:**  
`get_patcher_configs()` returns a raw `const*` into `m_arg2patcher` exactly as
before.  `symbol_patcher` holds a raw `const patcher_config*` and writes
directly into BO mappings.  The data layout and pointer relationships are
identical; only the construction-time code that fills `m_arg2patcher` changes.
Memory footprint of `m_arg2patcher` is identical — same map structure, same
`patcher_config` objects with the same `patch_config` vectors.

**Section buffer maps (`m_instr_buf_map`, `m_ctrlcodes_map`, etc.):**  
`aiebu::elf` does not expose its internal `section_buf` maps — these remain
owned by `elf_aie_gen2` and `elf_aie_gen2_plus` in XRT.  The buffer init
functions (`initialize_section_buf_map`, `initialize_column_ctrlcode`, etc.)
are rewritten to iterate the group/section maps obtained from `aiebu::elf`
rather than walking `m_elfio.sections` directly:

```cpp
// before: iterating m_elfio.sections
for (const auto& sec : m_elfio.sections) { ... sec->get_data() ... }

// after: iterating via aiebu::elf maps + get_section()
for (const auto& [grp_idx, sec_ids] : m_elf.get_group_to_sections_map()) {
  for (auto sec_idx : sec_ids) {
    // resolve section name from the index — requires a new
    // get_section_name(uint32_t index) accessor on aiebu::elf,
    // or alternatively the section names are stored in the
    // group map during aiebu::elf parsing (preferred).
  }
}
```

This reveals a missing accessor: `aiebu::elf` must expose section names by
index so `elf_aie_gen2` / `elf_aie_gen2_plus` can identify which buffer type
each section belongs to without holding `m_elfio` themselves.  Add to
`aiebu::elf`:

```cpp
// Returns the name of section at index, or empty string if not found.
std::string get_section_name(uint32_t index) const;
```

Alternatively, the buffer maps can be built during `aiebu::elf` parsing and
exposed through typed accessors — but that is Phase 2 scope.  For Step 1.2,
`get_section_name(uint32_t)` is the minimal addition required.

**`buf::append_section_data()` signature:**  
Currently takes `const ELFIO::section*`.  After this step it takes
`aiebu::detail::span<const std::byte>` (from `m_elf.get_section(name)`).
The `unique_ptr<ELFIO::section>` overload is also removed.  `buf` itself
(`elf_int.h`) gains no ELFIO dependency.

**`get_pdi()` on `elf_impl` / `module_config_aie_gen2::elf_parent`:**  
Currently `elf_aie_gen2::get_pdi()` returns `const buf&` — a zero-copy
reference into its own `m_pdi_buf_map`.  After Step 1.2, PDI data lives
inside `aiebu::elf`.  Replace the `get_pdi()` virtual with a size+copy pair
on `elf_impl` that forwards to `m_elf`:

```cpp
size_t get_pdi_size(const std::string& symbol) const;
void   copy_pdi(const std::string& symbol, aiebu::detail::span<std::byte> dest) const;
```

`xrt_module.cpp` call sites change from:
```cpp
const auto& pdi_data = m_config.elf_parent->get_pdi(symbol);
auto pdi_bo = xbi::create_bo(m_hwctx, pdi_data.size(), ...);
fill_bo_with_data(pdi_bo, pdi_data);
```
to:
```cpp
auto sz = m_config.elf_parent->get_pdi_size(symbol);
auto pdi_bo = xbi::create_bo(m_hwctx, sz, ...);
m_config.elf_parent->copy_pdi(symbol, {pdi_bo.map<std::byte*>(), sz});
```

The `elf_parent` back-pointer in `module_config_aie_gen2` is retained for
this step and removed in Step 2 when `module_config` is retired.  Similarly,
`get_ctrlpkt_pm_buf_size()` / `copy_ctrlpkt_pm_buf()` replace the
`m_ctrlpkt_pm_bufs` map reference in `module_config_aie_gen2`.

`m_platform` is set from `m_elf.get_platform()` and cast to `xrt::elf::platform`
(same numeric values, so a `static_cast<uint8_t>` round-trip is safe).

**`buf` struct in `elf_int.h`:** Currently `buf::append_section_data()` takes
`const ELFIO::section*`.  After this step it takes
`aiebu::detail::span<const std::byte>` from `m_elf.get_section()`.
The ELFIO-typed overloads are removed.  `buf` gains no ELFIO dependency.

**Missing `aiebu::elf` accessor — `get_section_name(uint32_t)`:**  
As noted above, this must be added to `aiebu::elf` and `elf_reader` before
Step 1.2 can proceed.  It is a trivial addition: `m_elfio.sections[index]`
returns the section; return its name or empty string.  This should be
committed to the aiebu `elfio_migration` branch as a preparatory step.

**Exit criterion:** `xrt_elf.cpp` and `elf_int.h` no longer include
`<elfio/elfio.hpp>`.  XRT builds and existing tests pass.

#### Implementation notes (step 1.2)

**Files changed:** `elf_int.h`, `xrt_elf.cpp`, `xrt_module.cpp`,
`xrt_kernel.cpp`, `aiebu/src/cpp/include/aiebu/elf.h`,
`aiebu/src/cpp/elf/elf_reader.cpp`

**`elf_impl` — constructor and data members:**  
`m_elfio` is replaced by `m_elf` (type `aiebu::elf`).  The constructor now
takes `aiebu::elf&&` and derives `m_platform` from `m_elf.get_os_abi()`.
`m_kernels` and `m_arg2patcher` are initialised directly in the initializer
list via two static helpers (`create_kernels`, `create_arg2patcher`) defined
in the anonymous namespace before `namespace xrt` — required so they are
visible at the point of use in the initializer list.

**`parse_sections()` eliminated:**  
The method is removed entirely.  Kernel translation (`create_kernels`) and
patcher-table construction (`create_arg2patcher`) are now static free
functions called from the `elf_impl` constructor initializer list.

**Group/section maps not copied:**  
The spec proposed copying `m_section_to_group_map`, `m_group_to_sections_map`,
and `m_kernel_name_to_id_map` into `elf_impl`.  These were eliminated — no
XRT consumer read them after construction; all access goes through
`aiebu::elf` virtual accessors instead.

**`buf` struct removed from `elf_int.h`:**  
`struct buf`, `instr_buf`, `control_packet`, `ctrlcode` type aliases, and all
ELFIO-typed overloads of `append_section_data()` are removed.  The module_run
buffer creation path now calls `elf_impl::get_instr_buf_size()` /
`copy_instr_buf()` etc. directly (see buffer accessor section below).

**`elf_aie_gen2` and `elf_aie_gen2_plus` — gutted to shells:**  
All buffer maps (`m_instr_buf_map`, `m_ctrlcodes_map`, etc.), all buffer
initialisation methods, all `.rela.dyn` walking, and `get_module_config()`
are removed.  Each derived class now contains only a constructor (trace point
only, body empty), `is_group_elf()`, and `get_ert_opcode()`.
`get_ctrlcode_id()` was promoted to a non-virtual on `elf_impl` since both
overrides were identical.

**Buffer accessor API on `elf_impl`:**  
All buffer access uses size+copy pairs forwarding directly to `aiebu::elf`
virtual methods (`get_instr_buf_size`/`copy_instr_buf`, etc.).  `module_run`
calls these with the `ctrl_code_id` it already holds, allocates a BO, and
copies directly into the BO mapping — no intermediate heap buffer.

**`module_config_aie_gen2/plus` and `get_module_config()` removed:**  
Both config structs and the `get_module_config()` pure virtual are gone.
`module_run_aie_gen2` and `module_run_aie_gen2_plus` hold only `m_elf_impl`
and call buffer accessors directly.  `elf_parent` back-pointer eliminated.

**`has_pdi()` added to `aiebu::elf`:**  
`get_ert_opcode()` originally checked `!m_pdi_buf_map.empty()` — true if any
`.pdi.*` section is present in the ELF, regardless of relocations.  An
intermediate draft used `get_patch_points()` iteration (O(N)) and then
`!m_ctrl_pdi_map.empty()` (only true when a relocation references a PDI
symbol), both of which are subtly different from the original.  The final
implementation backs `has_pdi()` with `!m_pdi_buf_map.empty()`, which is
faithful to the original semantic and O(1).

**`aiebu::detail::span` relocated:**  
`detail/span.h` moved to `aiebu/detail/span.h` so that consumers linking
against `aiebu_static` can reach it via the aiebu include interface.

**ELFIO transitional include in `elf_int.h`:**  
`<elfio/elfio.hpp>` is re-added to `elf_int.h` with a transitional comment
because external submodules (`xdna-driver` shim tests, `xdp` elf_helpers)
access `ELFIO::elfio` through `elf_impl::get_elfio()`.  Removed in Step 1.3.

**`get_elfio()` escape hatch:**  
`get_elfio()` is added to both `aiebu::elf` (returning `const ELFIO::elfio&`)
and `elf_impl` (forwarding to `m_elf.get_elfio()`).  Marked transitional;
removed in Step 1.3.

**`get_patch_points()` — no copy, cleared after use:**  
`get_patch_points()` now returns `const&` into `elf_reader::m_patch_points`
(zero allocation).  `create_arg2patcher()` iterates this reference once to
build `m_arg2patcher`, then the `elf_impl` constructor calls
`m_elf.clear_patch_points()` to free `m_patch_points` immediately.  This
eliminates the steady-state duplication that would otherwise exist between
`m_patch_points` and `m_arg2patcher` for the ELF's lifetime.

The type boundary between `aiebu::elf::patch_point` and
`xrt_core::elf_patcher::patch_config` means `m_arg2patcher` cannot reference
`m_patch_points` data directly — a translation copy is unavoidable while
patching lives in XRT.  Both `m_patch_points` and `m_arg2patcher` are
**Phase 1 only**: Phase 2 removes `m_arg2patcher` (patching moves to AIEBU)
and with it the need for `m_patch_points` in AIEBU at all.

**`get_pdi_symbols(uint32_t ctrl_code_id)` added to `aiebu::elf`:**  
`module_run_aie_gen2::create_instruction_buf()` previously called
`get_patch_points()` and walked all groups and all relocations to find PDI
symbols for `m_ctrl_code_id` — O(N) with a deep copy.  `get_pdi_symbols()`
returns `const std::unordered_set<std::string>&` into `m_ctrl_pdi_map`
directly indexed by `ctrl_code_id` — O(1), zero allocation.

**Critical path unchanged:**  
`m_arg2patcher` layout, `get_patcher_configs()` raw-pointer return, and
`symbol_patcher::patch_symbol()` are byte-for-byte identical to Step 1.1.
The construction-time translation (`create_arg2patcher`) runs once and is
off the hot path.

---

### Step 1.3 — Remove `get_elfio()` from `elf_impl`; fix its two call sites

**Where:** `elf_int.h`, `xrt_kernel.cpp`, `xdp/.../aie_dtrace/ve2/elf_helper.cpp`,
`xdp/.../aie_profile/ve2/elf_helper.cpp`

`get_elfio()` is currently the only method that leaks `ELFIO::elfio` outside
`elf_impl`.  It has exactly two call sites:

1. **`xrt_kernel.cpp:5199`** — `aiebu::AIEDebug dbg(elf_impl_ptr->get_elfio())`  
   Fix: change `aiebu::AIEDebug` to accept `const aiebu::elf&` instead of
   `const ELFIO::elfio&`.  The constructor change is in AIEBU.  The XRT call
   site becomes `aiebu::AIEDebug dbg(elf_impl_ptr->get_aiebu_elf())` where
   `get_aiebu_elf()` returns `const aiebu::elf&`.  
   Alternatively, once AIEBU controls the ELF, `AIEDebug` can be constructed
   from the `aiebu::elf` handle directly without going through `elf_impl` at
   all.

2. **`xdp/.../elf_helper.cpp` (both dtrace and aie_profile)**  
   Both files do:
   ```cpp
   auto* impl = static_cast<xrt::elf_impl*>(elf_handle);
   auto& elfio_ref = impl->get_elfio();
   const_cast<ELFIO::elfio&>(elfio_ref).save(ss);
   ```
   Fix: add `void save(std::ostream&) const` to `elf_impl` (delegates to
   `m_elf.save()`).  The xdp call sites become:
   ```cpp
   auto* impl = static_cast<xrt::elf_impl*>(elf_handle);
   impl->save(ss);
   ```
   The ELFIO `const_cast` disappears.

After these changes, remove `get_elfio()` from `elf_impl` and its declaration
in `elf_int.h`.

**Exit criterion:** `get_elfio()` does not exist anywhere in XRT.  
`<elfio/elfio.hpp>` does not appear in any XRT source file.

---

### Step 1.4 — Remove XRT's bundled ELFIO include paths (the submodule stays, for ARIO)

**Where:** CMakeLists files

With no remaining `#include <elfio/elfio.hpp>` in XRT, no XRT target needs ELFIO's
headers on its include path, and AIEBU's own ELFIO copy is the only ELFIO that
ELF services come from.

The bundled copy itself (the `src/runtime_src/core/common/elf` submodule)
**cannot be removed from XRT yet.**  It also holds ARIO, a single-header reader
for `ar` archives, and `core/common/archive.cpp` includes `<ario/ario.hpp>`.
That file is part of `core_common_library_objects` and is used by the `xrt-smi`
test runner (`core/tools/common/TestRunner.cpp`).  So:

- Remove the ELFIO include path from every target except the one that builds
  `archive.cpp` (`core_common_library_objects`, in `core/common/CMakeLists.txt`):
  that is `core/common/api`, `core/common/runner`, `core/common/xdp`,
  `runtime_src/hip/api` and the four xdp plugins (`aie_halt`, `aie_profile`,
  `aie_trace`, `aie_dtrace`).  Checked by compiling every XRT translation unit
  that lists the path without it: all build except `archive.cpp`.
- Keep the submodule, and the include path for `core_common_library_objects`.
- Dropping the submodule later needs a replacement for ARIO: vendor
  `ario/ario.hpp` (one header; check its licence) or use another `ar` reader.
  That is outside this migration.

**Exit criterion:** no XRT target except the one that builds `archive.cpp` has the
ELFIO include path.  No XRT source includes an ELFIO header.  The submodule
remains, for ARIO.  AIEBU keeps its own ELFIO copy and XRT links against AIEBU to
get ELF services.

---

### Phase 1 — Summary of changed files

| File | Change |
|------|--------|
| `aiebu/src/cpp/include/aiebu/elf.h` | New: `aiebu::elf` reader class |
| `aiebu/src/cpp/elf/elf_reader.cpp` | New: implementation |
| `core/common/api/elf_int.h` | Replace `ELFIO::elfio m_elfio` with `aiebu::elf m_elf`; remove ELFIO includes; update `buf`; add `save()`, `get_aiebu_elf()`; remove `get_elfio()` |
| `core/common/api/xrt_elf.cpp` | Rewrite factory + `parse_sections()` to use `aiebu::elf`; remove ELFIO includes |
| `xdp/.../aie_dtrace/ve2/elf_helper.cpp` | Replace `get_elfio()` + `elfio.save()` with `elf_impl::save()` |
| `xdp/.../aie_profile/ve2/elf_helper.cpp` | Same |
| `core/common/api/xrt_kernel.cpp` | Replace `AIEDebug(get_elfio())` with `AIEDebug(get_aiebu_elf())` |
| AIEBU: `aiebu/src/cpp/aiebu_debug.h/.cpp` | Change `AIEDebug` constructor to accept `const aiebu::elf&` |
| CMakeLists (XRT) | Remove the ELFIO include path from targets that do not build `archive.cpp`; the ELFIO submodule stays for ARIO (Step 1.4) |

`xrt_module.cpp`, `module_int.h`, `xrt_hw_context.cpp`, `xrt_kernel.cpp`
(other than the `AIEDebug` line), and all xdp profiling code that references
`elf_impl*` opaquely — **no changes required**.  `elf_impl`'s public interface
for those callers is unchanged.

---

## Phase 2 — Move patching to AIEBU; retire `elf_patcher.h`

**Goal:** XRT no longer understands ELF relocation encoding or firmware
descriptor bit layouts.  `elf_patcher.h` is retired.  AIEBU provides a
per-run `patch_context` object that XRT uses to apply patches by writing a
raw address into a mapped BO buffer.  `xrt::elf`'s public ABI is unchanged.

---

### 2.1 — Patching background and new design

#### How patching works today

Before an AI Engine kernel can run, the host must patch several pre-assembled
control-code buffers: it writes the physical (device-side) address of each
argument BO into specific byte offsets within the instruction stream.  The
hardware firmware reads those patched addresses at execution time to set up
DMA descriptors.  This is called *patching*.

The process has three distinct phases:

**Parse time (once per `xrt::elf` load):**
XRT walks the `.rela.dyn` section of the ELF — a standard ELF dynamic
relocation table that AIEBU's assembler emits.  Each relocation entry encodes:

- **Which buffer** to patch (`.ctrltext`, `.ctrlpkt`, `.preempt_save`, etc.)
  — in the section index / name.
- **Where in that buffer** — the relocation's `r_offset` gives the absolute
  byte offset within the assembled section.
- **How to encode the address** — the relocation's addend encodes a *patch
  schema* tag (e.g. `patch57`, `patch_ctrl48`, `shim_dma_base_addr`) that
  identifies the firmware descriptor bit layout to use.
- **Which argument** this patch point belongs to — the relocation's symbol
  index resolves to a `.dynsym` entry whose name is the argument name.

Each parsed relocation becomes a `patch_config` struct (offset + base BO
offset + mask).  Related configs are grouped into a `patcher_config`
(schema tag + buffer type + all configs for one argument name).  The full
collection is `m_arg2patcher`, a
`map<ctrl_code_id, map<key_string, patcher_config>>` stored in `elf_impl`
and shared read-only across all `module_run` instances.

**Module-run construction time:**
`module_run` stores a raw `const*` into `m_arg2patcher` for its
`ctrl_code_id`.  It creates `symbol_patcher` objects lazily — one per unique
argument key encountered at runtime.  Each `symbol_patcher` holds a pointer
to the shared `patcher_config` and owns its own `patch_state` (a
`vector<patch_state>` with one entry per patch location, tracking a dirty
flag and the original BD word backup used for incremental updates).

**Hot path (every `set_arg_value` call):**
`patch_helper()` maps the BO, looks up the `symbol_patcher` for the given
argument key, and calls `patch_symbol()`.  `patch_symbol()` loops over the
`patch_config` entries in the shared config and calls the appropriate
hardware-specific write function:

| Schema tag | Function | Description |
|---|---|---|
| `shim_dma_48` | `patch_shim48` | AIE2P shim DMA 48-bit address in BD |
| `shim_dma_base_addr` | `patch57` | AIE2PS 57-bit address in BD |
| `shim_dma_aie4_base_addr` | `patch57_aie4` | AIE4 57-bit address variant |
| `control_packet_48` | `patch_ctrl48` | Control packet 48-bit address |
| `control_packet_57` | `patch_ctrl57` | Control packet 57-bit (AIE2PS) |
| `control_packet_57_aie4` | `patch_ctrl57_aie4` | Control packet 57-bit (AIE4) |
| `address_64` | `patch64` | PDI 64-bit address |
| `scalar_32bit` | `patch32` | 32-bit scalar with mask |
| `pl_ddr_64` | `patch_pl_ddr64` | PL kernel wts_params DDR address |

After writing, `patch_symbol()` marks the patch location dirty and, on the
first run, syncs the entire BO to device memory.  Subsequent runs sync only
dirty regions, identified by comparing current BD words against the saved
originals in `patch_state::bd_data_ptrs`.

#### Why firmware write logic belongs in AIEBU

The nine patch functions listed above are entirely determined by the
AI Engine DMA descriptor format — a hardware specification that AIEBU's
assembler already encodes into the `.rela.dyn` addend.  The addend encodes
the schema tag; AIEBU writes the tag; XRT reads it back and dispatches to
the matching write function.  Every time the firmware introduces a new
descriptor variant, `elf_patcher.cpp` in XRT must be updated — but the
relevant specification is AIEBU's, not XRT's.

AIEBU already parses `.rela.dyn` to expose `get_patch_points()`.  It has
every piece of information required to also perform the write.  Moving the
write logic to AIEBU eliminates the cross-layer dependency and places
firmware ABI knowledge where it belongs.

#### Design — `patch_context`

The key constraint is that XRT owns `xrt::bo` objects and their device
addresses; AIEBU must not depend on `xrt::bo`.  This is solved by a clean
boundary: XRT maps the BO, hands AIEBU a raw byte pointer and buffer size,
AIEBU performs the write and reports back which byte ranges it touched, then
XRT syncs those ranges.

**Lookup is split from write — `find()` then `patch()`:**  
Today's `patch_helper()` (`xrt_module.cpp:269-321`) resolves an argument's
relocation key using only `m_patcher_configs` — no BO is touched — and
returns `false` immediately on a miss; `bo.map()`/`bo.sync()` only happen
after a hit, inside `symbol_patcher::patch_symbol()`.  This matters because
Gen2+ tries one argument against every ctrlpkt BO in `m_ctrlpkt_bos`
(`xrt_module.cpp:1126-1137`) — most of those attempts miss, and today's code
never maps a BO for a miss.

A single combined `patch(buf, buf_size, arg_name, ...)` call would force XRT
to map the BO *before* knowing whether the argument even targets it — mapping
every candidate ctrlpkt BO for every argument on Gen2+, not just the one that
resolves.  `patch_context` therefore exposes two calls:

- `find(arg_name, arg_index, type) -> optional<reloc_id>` — metadata-only
  lookup against the ELF's permanent table.  No buffer, no `bo.map()`, same
  cost shape as today's `m_patcher_configs->find()`.
- `patch(reloc_id, buf, buf_size, addr, is_arg) -> patch_result` — write,
  given an id already confirmed by `find()` and a buffer XRT has therefore
  decided is worth mapping.

XRT's hot path calls `find()` against each candidate BO's section first
(cheap, matching today's try-and-skip loop exactly), and only calls
`bo.map()` for the BO that resolves.

**`reloc_id` replaces string-keyed completion tracking:**  
`reloc_id` is a small, dense, per-`grp_idx` integer (`0 <= id <
expected_patch_count()`) assigned once when AIEBU builds its patch table at
ELF parse time — the same table that replaces `m_arg2patcher`.  Because it's
dense and known-bounded at `patch_context` construction time, XRT's
completion/pending tracking is a `std::vector<bool>` sized to
`expected_patch_count()` once, at construction — flipping a bit on each
patch, not inserting into a `std::set<std::string>`.  Nothing is recorded as
a string anywhere; `reloc_id` is what gets recorded, so `patch_result`
carries no key.

The lookup *input* is still a name and, for Gen2+'s ctrlpkt loop, a section
identity per candidate.  That input cannot go away — AIEBU has to be told
which argument is meant — so the goal is to not pay more for it than today
does, and to not rebuild it inside the per-submission loop when it can be
resolved once:

- `find()` takes `arg_name`/`arg_index` as `std::string_view`/
  `std::optional<uint32_t>`, not owning `std::string`/string-encoded-index —
  no temporary string construction just to make the call.
- The Gen2+ ctrlpkt loop's `sym_name` (today recomputed by
  `get_symbol_name_from_section_name(name)` **inside** the per-submission
  loop, `xrt_module.cpp:1130`) is resolved **once**, when `m_ctrlpkt_bos` is
  populated in `create_ctrlpkt_bufs()` (`xrt_module.cpp:902-923`), and cached
  alongside each BO.  `find()` takes it as a separate `section_id` parameter
  rather than having the caller concatenate `argnm + sym_name` into a new
  string on every call — AIEBU resolves `(arg_name, arg_index, type,
  section_id)` against its own table internally (a multi-level lookup keyed
  by `type`/`section_id` first, then name-or-index — not a flat concatenated
  string), so no concatenation happens on *either* side of the call, not just
  the completion-tracking side.  This is a real fix, not a relabeling: today's
  code concatenates `argnm + sym_name` and `std::to_string(index) + sym_name`
  freshly on every single candidate-BO probe, every submission
  (`xrt_module.cpp:1133-1134`); after this change that concatenation doesn't
  happen at all, on the common lookup path or the miss path.
- AIEBU's own name/index-to-id table (the structure `find()` queries) is
  real, persistent, per-ELF storage — it is what the Step 2.1b memory
  measurement should count, not this design's prose.  It replaces
  `m_arg2patcher`'s inner maps, which were the same order of magnitude of
  storage for the same purpose, so this isn't expected to be a new cost
  class, but it hasn't been measured either.

**Sync ranges are derived at iteration time, not stored:**  
`patch_symbol()` in `elf_patcher.cpp` currently calls `bo.sync()` itself,
using `required_patch_bytes(schema)` to sync exactly the words touched at each
patch location (`elf_patcher.cpp:270`), with a narrower two-word sub-sync for
`pl_ddr_64` (`elf_patcher.cpp:321`).  Which bytes a site touches is a pure
function of data already stored per site for the write itself —
`offset_to_patch_buffer`, the id's `schema`, and (for `scalar_32bit`) whether
`mask` is zero — so a separate, persistent `patch_range` record per site
would duplicate data that already has to exist.  Instead, `patch_result::ranges`
is `patch_range_view`, a small forward-iterable object that computes each
`patch_range` from the id's existing site records at iteration time: no range
list is built or stored anywhere, at parse time or per call.  Iterating a
zero-mask `scalar_32bit` id, or a buffer that's never been touched, costs
nothing beyond the per-site arithmetic XRT already needs for the write.

**All-or-nothing bounds validation is O(1), not a second walk:**  
Today's bounds check happens inline, one site at a time, immediately before
that site is written (`elf_patcher.cpp:237-243`) — which means a failure
partway through a multi-site id can leave earlier sites already written (and,
if `!first`, already synced to device) before the exception propagates.
That's not actually all-or-nothing today.  Validating every site before
writing any of them — the guarantee this design adds — doesn't require
walking the sites twice: AIEBU precomputes, once per id at ELF parse time,
the maximum end offset across all of that id's sites (using checked
arithmetic), and `patch()` validates that in O(1) per call: `max_end_offset
<= buf_size`.  This preserves the distinction between "bytes a site must have
available" (the bounds check) and "bytes XRT syncs" (the narrower `pl_ddr_64`
sub-range) — they were never the same quantity and still aren't.

**Alignment is a function of `base + offset`, not of either alone:**  
`patch32()`'s existing check (`elf_patcher.cpp:113-114`) tests
`(base + offset) % 4 == 0` — the *effective* address — and only runs when
`config.mask != 0` (a zero-mask `scalar_32bit` site never calls `patch32()`
at all, so its alignment is never checked).  The check must therefore not
be split into "is `offset_to_patch_buffer` 4-byte aligned" and "is the mapped
base 4-byte aligned" as independent tests: `(base + offset) % 4 == 0` does
**not** imply `base % 4 == 0` and `offset % 4 == 0` separately — e.g.
`base % 4 == 1` and `offset % 4 == 3` sum to an aligned effective address
even though neither operand is aligned on its own.  Checking them
independently would reject a buffer that is actually fine, a real behavior
change for the raw/shim path (`patch_raw()` patches caller-supplied buffers
rather than `xrt::bo` mappings, which are page-aligned in practice).

The fix: for each nonzero-mask `scalar_32bit` site, precompute the *required*
base residue mod 4 — `(-offset) mod 4`, the value `base % 4` must equal for
the effective address to land on a 4-byte boundary — once at ELF parse time.
If every nonzero-mask `scalar_32bit` site for an id requires the same
residue (the expected case), `patch()` checks `base % 4 == required_residue`
once per call, in O(1); if sites genuinely disagree (a degenerate case worth
asserting against during parsing, not optimizing for), fall back to checking
each site's own required residue against `base % 4` — still O(sites for this
id), not O(buffer size), and still evaluated before any write per the
all-or-nothing rule above.

**One `patch_context` per run, held by value:**  
`patch_context(elf, grp_idx, ddr_bias)` covers every buffer the group's
arguments can target — `m_buffer`/`m_instr_bo`, every section in
`m_ctrlpkt_bos`, `pad`, preemption buffers.  One instance per `module_run`,
not one per BO: the existing key-disambiguation scheme (`type`, plus XRT's
`sym_name` augmentation for an argument shared across multiple ctrlpkt
sections — see the multi-ctrlpkt test case below) already distinguishes
sites across different physical buffers, so a separate `patch_context` per
buffer would just be redundant views into the same per-group table.
`module_run` holds it **by value** — `aiebu::patch_context m_patch_ctx;`,
constructed in the initializer list from `elf`, `m_ctrl_code_id`, and
`get_ddr_aie_addr_offset()`, all available at that point — not
`std::unique_ptr<aiebu::patch_context>` built via `make_unique`.
`make_unique` would itself be one heap allocation for the wrapped object;
holding by value avoids it, and avoids constructing one `patch_context` per
`m_ctrlpkt_bos` entry in favor of the single shared instance described above.

**BD-word cache allocated only for `is_arg == true`:**  
Today's `symbol_patcher` constructor (`elf_patcher.cpp:85-96`) unconditionally
sizes a `bd_data_ptrs` backup vector for every patch_config, even for
`is_arg == false` sites (scratchpad, preempt, PDI, per-column control-code
addresses) whose values are written once and never read back —
`patch_symbol()`'s restore/cache logic is gated on `is_arg`
(`elf_patcher.cpp:251-264`) but the allocation that backs it isn't.  This is
a pre-existing inefficiency, not something Phase 2 introduces, but since
`patch_context` is building this state fresh anyway, it should fix it:
allocate the per-id BD-word cache lazily on first `patch()` call for that
id, and only when `is_arg == true`.  A write-once site costs no cache
allocation at all, ever.

**DDR address bias is schema-selective, supplied by XRT at construction:**  
`get_ddr_aie_addr_offset()` (`elf_patcher.cpp:56`) reads
`XCL_EMULATION_DEVICE_TARGET` at runtime and returns `0` on `npu3_snl`
emulation, `0x80000000` otherwise.  Exactly four encoding functions add this
bias to the patch value:

| Schema | Bias applied |
|---|---|
| `shim_dma_48` (`patch_shim48`) | yes |
| `control_packet_48` (`patch_ctrl48`) | yes |
| `shim_dma_aie4_base_addr` (`patch57_aie4`) | yes |
| `control_packet_57_aie4` (`patch_ctrl57_aie4`) | yes |
| `shim_dma_base_addr` (`patch57`) | **no** |
| `control_packet_57` (`patch_ctrl57`) | **no** |
| `pl_ddr_64` (`patch_pl_ddr64`) | **no** |
| `address_64` | **no** |
| `scalar_32bit` | **no** |

Applying the bias unconditionally before calling `patch()` would corrupt PDI
addresses, PL DDR addresses, and unmasked scalar values.  Instead, XRT calls
`get_ddr_aie_addr_offset()` once at `patch_context` construction and passes the
result as `ddr_bias`; AIEBU stores it and adds it only inside the four encoding
functions that require it.  `patch_context::patch()` receives `addr` unchanged.

**`aiebu::detail::span`, not `std::span`:**  
XRT builds at C++17 (`src/CMake/settings.cmake:3-6`); `std::span` is C++20.
AIEBU already has its own non-owning span type for exactly this reason —
`get_section()` and every `copy_*()` accessor use `aiebu::detail::span`
(`aiebu/include/aiebu/elf.h:190` et al.).  Where this design needs a
non-owning view of contiguous data, it uses the same type.

```cpp
namespace aiebu {

// Opaque, stable identifier for one resolved relocation site within a
// patch_context's group.  Dense: 0 <= id < expected_patch_count() for that
// group.  Assigned once when AIEBU builds its permanent per-ELF patch table
// at parse time (the Phase 2 replacement for m_arg2patcher); stable for the
// life of the aiebu::elf.  XRT uses this for completion tracking instead of
// a string key -- see "reloc_id replaces string-keyed completion tracking"
// above.
enum class reloc_id : uint32_t {};

// One byte range within a mapped BO that was written and must be synced to
// device.  Produced by patch_range_view on demand -- never stored as a
// separate per-site record (see "Sync ranges are derived..." above).
struct patch_range {
  uint64_t offset;
  uint32_t size;
};

// Forward-iterable, lazily-computed view over the sync ranges for one
// patch() call.  Wraps the same per-site records (offset, schema, mask)
// already held for the write; computes each patch_range from them on
// iteration.  A zero-mask scalar_32bit site is skipped during iteration,
// not filtered into a stored list beforehand -- there's no "beforehand".
class patch_range_view {
public:
  class iterator {
  public:
    patch_range operator*() const;  // by value: computed, not stored
    iterator& operator++();
    bool operator!=(const iterator&) const;
  };
  iterator begin() const;
  iterator end() const;
  bool empty() const;  // true for a zero-mask scalar_32bit id
};

struct patch_result {
  patch_range_view ranges;  // bytes written; may be empty (zero-mask scalar_32bit)
};

// patch_context — per-run-instance patching state for one group: grp_idx, also
// called ctrl_code_id (see "Terms" in the Background).
//
// Created once per module_run at construction time, held by value (not
// std::unique_ptr -- see "One patch_context per run" above).
// Thread-safe: each module_run holds its own independent instance.
class patch_context {
public:
  // ddr_bias: value from get_ddr_aie_addr_offset() -- 0x80000000 normally,
  //           0 on npu3_snl emulation.  Stored and applied by schema inside
  //           each encoding function that requires it.
  //
  // O(1): references the ELF-lifetime internal patch table built once at
  // ELF parse time; does no relocation walking and allocates no config
  // data of its own.
  //
  // Succeeds even when grp_idx has an empty patch table -- a module run
  // with no patchable arguments is valid.  In that case find() returns
  // nullopt for every key and expected_patch_count() returns 0.  XRT still
  // uploads the BO on first submission through m_first_patch /
  // sync_if_dirty(), independent of whether any patching occurred.  The
  // constructor does NOT replace the three distinct errors the raw shim
  // path currently produces; those remain caller-side checks in the XRT
  // wrapper (see patch_raw() below).
  patch_context(const aiebu::elf& elf, uint32_t grp_idx, uint64_t ddr_bias = 0);
  ~patch_context();

  // find() -- metadata-only lookup; no buffer required, no bo.map(), no
  // string concatenation on either side of the call (see "reloc_id
  // replaces..." above).
  //
  // arg_name:   argument name as it appears in the ELF .dynsym table --
  //             a view, not an owning string; no temporary constructed
  //             just to make this call.
  // arg_index:  positional fallback, tried if arg_name doesn't resolve.
  //             nullopt skips the index fallback entirely.
  // type:       which buffer section this patch targets (ctrltext, ctrlpkt, …).
  // section_id: disambiguates the same arg_name across multiple sections of
  //             the same buf_type within one group (Gen2+'s multiple ctrlpkt
  //             sections) -- resolve this ONCE per section when the BO is
  //             set up (e.g. in create_ctrlpkt_bufs()) and reuse it on every
  //             call; do not recompute it per submission.  Empty for types
  //             that don't need disambiguation (ctrltext, pad, ...).
  //
  // Returns nullopt if neither arg_name nor arg_index resolves for this
  // (type, section_id).  Callers that must try one argument against several
  // candidate buffers (Gen2+ ctrlpkt BOs) call find() per candidate and only
  // map/patch the one that resolves.
  std::optional<reloc_id>
  find(std::string_view arg_name, std::optional<uint32_t> arg_index,
       buf_type type, std::string_view section_id = {}) const;

  // patch() -- write addr at every site for an already-resolved id.
  //
  // id:      must come from this same patch_context instance's find().
  // buf / buf_size: the BO mapping for the buffer id targets -- the caller
  //          has already matched id to the right physical BO via find().
  // addr:    device-side address, unchanged -- do NOT pre-add ddr_bias;
  //          AIEBU applies the bias by schema using the value stored at
  //          construction.
  // is_arg:  true  — kernel argument; cache original BD words so they can
  //                  be restored before each re-patch on subsequent runs.
  //          false — internal BO address (scratchpad, preempt, PDI,
  //                  per-column control-code address); written once and
  //                  never changed -- no BD cache is allocated at all.
  //
  // All patch sites for id are bounds-checked (including 4-byte alignment
  // for scalar_32bit, matching patch32()'s existing check on the *effective*
  // address) before writing any of them, in O(1) -- see "All-or-nothing
  // bounds validation" and "Alignment is a function of base + offset" above.
  // Throws std::out_of_range if buf_size is too small, and
  // std::runtime_error("address is not 4 byte aligned for patch32") if the
  // mapped base's alignment can't satisfy a nonzero-mask scalar_32bit site;
  // buf is not modified in either case.  Alignment keeps its existing
  // runtime_error so it is not misreported as a bounds failure when XRT
  // rethrows out_of_range as xrt_core::error(-EINVAL, ...).  An unpatchable
  // schema (uc_dma_remote_ptr, unknown) also throws std::runtime_error, at
  // patch() time, as the XRT patcher does today.
  patch_result
  patch(reloc_id id, uint8_t* buf, size_t buf_size, uint64_t addr, bool is_arg = true);

  // expected_patch_count() -- number of distinct reloc_ids in this group.
  // Replaces m_patcher_configs->size() in XRT's sync_if_dirty() completion
  // check, and sizes XRT's std::vector<bool> completion/pending tracking
  // at patch_context construction time.
  uint32_t expected_patch_count() const;

  // patch_raw() -- stateless, single-call find+write for shim/test code
  // with no module_run and no long-lived patch_context
  // (xrt_module.cpp:1519).  Not subject to the find-before-map ordering
  // concern above: this path patches one already-allocated buffer and
  // never searches across multiple candidate BOs for one argument.
  //
  // Returns nullopt when arg_name/arg_index don't resolve to any
  // relocation in this group -- the XRT wrapper maps that to
  // "Failed to patch " + arg_name.  Throws only std::out_of_range, and
  // only for a bounds violation -- never merely for a miss.
  static std::optional<patch_result>
  patch_raw(uint8_t* buf, size_t buf_size,
            const aiebu::elf& elf, uint32_t grp_idx,
            std::string_view arg_name, std::optional<uint32_t> arg_index,
            uint64_t addr, buf_type type, uint64_t ddr_bias = 0);
};

} // namespace aiebu
```

XRT (`xrt_module.cpp`) changes at two points:

```cpp
// --- module_run construction (shared base -- both Gen2 and Gen2+) ---
// Before:
m_patcher_configs = m_elf_impl->get_patcher_configs(m_ctrl_code_id);

// After: one patch_context, held by value, covering every buffer in this
// group — no make_unique, no per-ctrlpkt-BO instances (see "One
// patch_context per run" above).  Shared by both platforms, since find()/
// patch() are used by both.
module_run(const xrt::elf& elf, xrt::hw_context hw_context, uint32_t id)
  : module_impl(elf)
  , m_ctrl_code_id(id)
  , m_patch_ctx(m_elf_impl->get_aiebu_elf(), m_ctrl_code_id, get_ddr_aie_addr_offset())
{ ... }

// --- module_run_aie_gen2_plus construction (Gen2+ only) ---
//
// Completion/pending tracking is Gen2+-specific state, same as the
// completion *check* already is today (Gen2's sync_if_dirty() has none --
// xrt_module.cpp:626).  It lives in the Gen2+ derived class, not the shared
// base, and is NOT constructed at all for a Gen2 module_run -- allocating a
// std::vector<bool> sized to expected_patch_count() for every Gen2 run,
// which never reads it, would be pure waste.
module_run_aie_gen2_plus(...)
  : module_run(...)
  , m_patched(m_patch_ctx.expected_patch_count())   // std::vector<bool>, all false
  , m_pending(m_patch_ctx.expected_patch_count())   // std::vector<bool>, all false
  , m_patched_count(0)                              // O(1) completion check -- see below
{ ... }

// --- create_ctrlpkt_bufs() (Gen2+, construction time) ---
//
// Before: m_ctrlpkt_bos is map<string name, xrt::bo>; the hot-path patch()
// recomputes sym_name from name via get_symbol_name_from_section_name()
// on every submission (xrt_module.cpp:1130).
//
// After: resolve each section's sym_name ONCE here and cache it alongside
// the BO -- it's static for the module_run's lifetime.  m_ctrlpkt_bos
// becomes map<string name, ctrlpkt_entry{xrt::bo bo; std::string sym_name;}>
// (or an equivalent parallel map).  The hot path below reads the cached
// sym_name instead of recomputing it.

// --- hot path: patch_helper (Gen2+ shown -- one argument, N candidate
// ctrlpkt BOs; Gen2 is the same shape with exactly one candidate buffer,
// and has no m_patched/m_pending/m_patched_count to update at all) ---
// Before:
patcher_it->second.patch_symbol(bo, addr, m_first_patch, is_arg);
// (patch_symbol calls bo.sync() internally for each patch location)

// After:
for (auto& [name, entry] : m_ctrlpkt_bos) {
  // entry.sym_name was resolved once in create_ctrlpkt_bufs() above --
  // no get_symbol_name_from_section_name() call and no string
  // concatenation here, on the hit path or the miss path.
  auto id = m_patch_ctx.find(argnm, static_cast<uint32_t>(index), type, entry.sym_name);
  if (!id)
    continue;                              // cheap miss -- entry.bo never mapped

  auto* buf = entry.bo.map<uint8_t*>();    // map only the BO that actually resolves
  aiebu::patch_result result;
  try {
    result = m_patch_ctx.patch(*id, buf, entry.bo.size(), value, is_arg);
  }
  catch (const std::out_of_range&) {       // buffer untouched (all-or-nothing)
    throw xrt_core::error(-EINVAL, "ELF patch offset exceeds instruction buffer");
  }
  m_dirty = true;                          // buffer written -- set before sync
  auto idx = static_cast<uint32_t>(*id);
  if (!m_first_patch && !m_needs_full_resync) {
    // Incremental path: sync only the written ranges inline.
    // If sync throws, mark the id pending so sync_if_dirty() can recover it
    // after a full re-upload — do not mark it patched yet.
    try {
      for (const auto& r : result.ranges)
        entry.bo.sync(XCL_BO_SYNC_BO_TO_DEVICE, r.size, r.offset);
      mark_patched(idx);                   // only after all ranges synced
    }
    catch (...) {
      m_needs_full_resync = true;
      m_pending[idx] = true;               // promoted to patched after full resync
      throw;
    }
  } else {
    // First run or already needs full resync: defer completion recording to
    // sync_if_dirty() where the full upload will happen.
    m_pending[idx] = true;
  }
}

// mark_patched() -- the ONLY place m_patched_count changes.  Guards the
// increment on a false→true transition so re-patching an already-completed
// id on a later submission (the normal case -- the same argument gets
// patched again next run with a new address) does not inflate the count.
void mark_patched(uint32_t idx)
{
  if (!m_patched[idx]) {
    m_patched[idx] = true;
    ++m_patched_count;
  }
}

// --- sync_if_dirty() (Gen2+, called once per module_run::submit()) ---
//
// Same priority rule as before: a pending full upload BLOCKS submission
// independently of the completion count, to cover the same two failure
// modes a sync failure can leave behind:
//   (a) new id: sync fails → not marked patched → completion check would
//       throw before the resync runs on retry.
//   (b) previously-completed id: sync fails on re-patch → still marked
//       patched from a prior run → completion check would pass →
//       submission would proceed with stale device data.
// Both are blocked by checking m_needs_full_resync before the count check.
// patch_helper() is shared between Gen2 and Gen2+, so either path can set
// m_needs_full_resync.  Each platform uses its own full-upload logic:
//   Gen2:   m_instr_bo  +  m_ctrlpkt_bo (if present)
//           +  m_preempt_save_bo / m_preempt_restore_bo (if present)
//   Gen2+:  m_buffer  +  all m_ctrlpkt_bos (map)
// The completion check (expected_patch_count()) is Gen2+-specific only —
// Gen2's sync_if_dirty() (xrt_module.cpp:626) has no such check, and Gen2's
// module_run has no m_patched/m_pending/m_patched_count to maintain at all.

if (m_first_patch || m_needs_full_resync) {
  do_full_sync_for_this_platform();           // existing per-platform BO set
  // Promotion scans m_pending, which is O(group size).  That is acceptable
  // because it runs only on first upload or recovery, never on an ordinary
  // dirty submission; the per-submission completion check below is O(1).
  for (size_t i = 0; i < m_pending.size(); ++i)
    if (m_pending[i]) { mark_patched(static_cast<uint32_t>(i)); m_pending[i] = false; }
  m_first_patch = false;
  m_needs_full_resync = false;
}

if (!m_dirty) return;

// Completion check — Gen2+ only; only runs after all pending uploads
// succeed.  O(1): m_patched_count is an incrementally-maintained counter,
// not a scan over m_patched, so re-patching one argument in a large group
// does not cost O(group size) per submission (std::set::size() is O(1)
// today and this preserves that).
//
// Ordering note: today this check runs BEFORE any upload, so an incomplete
// run throws without touching the device.  Recovery requires the upload to
// come first, so an incomplete run now uploads its BOs and then throws.
// This is harmless -- the device copy is simply current -- but it is a
// deliberate change in order.
if (m_patched_count != m_patch_ctx.expected_patch_count()) {
  throw std::runtime_error{"ctrlcode requires N patched arguments, but only M are patched"};
}

m_dirty = false;
```

`find()` is called once per candidate buffer, exactly as many times as
today's `patch_helper()` is — the only change from today's control flow is
that `m_patcher_configs->find()` (a map lookup XRT did itself) becomes
`m_patch_ctx.find()` (the same lookup, now behind the AIEBU boundary), and
`bo.map()` happens strictly after a hit, exactly as it does today.  This
replaces `m_patched_args`/`m_pending_keys` with `std::vector<bool>` and an
O(1) counter, scoped to Gen2+ only.  No string is recorded anywhere in this
path, and Gen2 pays nothing for completion state it never checks (today it
inserts into `m_patched_args` at `xrt_module.cpp:611,619` but never reads it;
the only reader is the Gen2+ completeness check).

The `is_arg = false` call sites (`xrt_module.cpp:956`, `981`, `986`, `993`)
pass `false` explicitly; `patch_helper`'s default of `true` for user arguments
is preserved by `patch()`'s defaulted `is_arg = true`.

#### Exception semantics

AIEBU throws `std::out_of_range` for a patch offset that exceeds the buffer
size.  XRT catches this at each `patch()` call site and re-throws as
`xrt_core::error(-EINVAL, "ELF patch offset exceeds instruction buffer")`,
preserving the existing error contract surfaced to users on Windows and Linux.
No AIEBU-specific exception type crosses the XRT/AIEBU boundary.

`find()` returns `std::nullopt` for an unknown arg/type (no throw); the
caller decides whether to treat this as a hard error — matching the current
`patch_helper` behaviour which returns `false` and lets the caller log or
throw.

**Raw shim errors — preserved in the XRT wrapper, not in AIEBU.**  
`patch_raw()` returns `std::optional<patch_result>` and never throws for
logic errors.  The three distinct errors from `xrt_module.cpp:1479-1517` are
enforced by the XRT `module_int::patch()` wrapper:

```cpp
// XRT module_int::patch() wrapper — pseudocode (matches xrt_module.cpp:1438 structure)
void patch(const xrt::module& mod, uint8_t* buf, size_t sz,
           const args_t* args, xrt_core::elf_patcher::buf_type type, uint32_t ctrl_code_id)
{
  // Platform-specific validation and ELF copy — UNCHANGED from current code.
  // This includes buffer-size checks, platform-specific type restrictions,
  // and the aie2p / gen2plus branching at xrt_module.cpp:1438.
  // For gen2plus this is where "No control code found for given id" is thrown
  // (ncols == 0 check at xrt_module.cpp:1480).
  validate_and_copy(elf, ctrl_code_id, type, buf, sz);  // existing logic retained

  // Copy-only path: ELF bytes are now in buf; nothing left to do.
  if (!args || args->empty())
    return;

  // Error 2: "No patcher configs found for given id".  patch_raw() builds its
  // own context internally; this O(1) construction is only for the empty check.
  if (aiebu::patch_context{elf, ctrl_code_id}.expected_patch_count() == 0)
    throw std::runtime_error{"No patcher configs found for given id"};

  // Patch the already-copied buffer in place, with positional index fallback.
  size_t index = 0;
  for (const auto& [arg_name, addr] : *args) {
    auto result = aiebu::patch_context::patch_raw(buf, sz, elf, ctrl_code_id,
        arg_name, static_cast<uint32_t>(index), addr, aiebu_type, get_ddr_aie_addr_offset());

    // Error 3: "Failed to patch arg_name"
    if (!result)
      throw std::runtime_error{"Failed to patch " + arg_name};

    ++index;
  }
}
```

This keeps AIEBU's API consistent (`patch_raw()` = pure function, returns a
result or nothing) and keeps the error strings in XRT where they belong.

#### Why this does not compromise runtime performance

The dominant cost of patching is the BO `sync()` cache flush to device memory.
The patch writes themselves are a handful of 32-bit word stores per argument.

| Property | Current | After Phase 2 |
|---|---|---|
| Lookup before any BO is touched | `m_patcher_configs->find()` — no `bo.map()` on a miss | `patch_context::find()` — identical shape, no `bo.map()` on a miss |
| Patch writes per hot call | Direct `patch57()` / `patch_ctrl48()` etc. | Same functions, now inside AIEBU — one extra call per `patch()` |
| BO mapping cost | `xrt::bo::map<uint8_t*>()`, only after a lookup hit | Unchanged — still called by XRT, still only after `find()` succeeds |
| Bounds validation per call | One check per site, interleaved with the write (not all-or-nothing — see below) | One O(1) check per call against a precomputed max end-offset, plus one O(1) base-alignment check derived from a precomputed required residue (not independent base/offset checks — see "Alignment is a function of..." above) — no second walk over sites |
| BO sync granularity | `bo.sync(patch_bytes, offset)` per location; two-word sub-sync for `pl_ddr_64` | Identical values, computed on iteration from the same per-site data `patcher_config` already walks today |
| Lookup-key construction (Gen2+ ctrlpkt loop) | `get_symbol_name_from_section_name(name)` + two string concatenations (`argnm + sym_name`, `std::to_string(index) + sym_name`) **every candidate, every submission** | `sym_name` resolved once in `create_ctrlpkt_bufs()`, cached; `find()` takes it as a separate parameter — no recomputation, no concatenation, on either the hit or miss path |
| Lazy per-key patcher creation | Per-key on first encounter | Per-id on first encounter, inside the single shared `patch_context` |
| BD word cache / restore for args | In `patch_state::bd_data_ptrs`, allocated for every site regardless of `is_arg` | Equivalent state, allocated **only when `is_arg == true`** — `is_arg == false` sites cost nothing |
| First-run full-sync logic | `m_first_patch` flag in `module_run` | Unchanged — `m_first_patch` stays in XRT; ranges unused on first run |
| Completion check cost (Gen2+) | `m_patched_args.size()` — `std::set::size()` is O(1) | `m_patched_count`, an incrementally-maintained counter — O(1); see `mark_patched()` in the hot-path pseudocode.  A scan such as `std::count()` over the bitset would be O(group size) on every dirty submission and is deliberately avoided. |
| Completion/pending tracking allocation | `std::set<std::string>` per run, grown on demand, **for both Gen2 and Gen2+** even though only Gen2+ ever reads a completion count | `std::vector<bool>` × 2 sized once at construction, **Gen2+ only** — not constructed at all for Gen2, which has no use for it |
| `patch_context` object itself | N/A (`get_patcher_configs()` returns a raw pointer, no object) | One per `module_run`, held **by value** — no `make_unique`, no heap allocation for the context object |

#### Memory usage

| Data structure | Current | After Phase 2 |
|---|---|---|
| `elf_impl::m_arg2patcher` | `map<ctrl_code_id, map<key, patcher_config>>` — lives for ELF lifetime | **Eliminated.** AIEBU's ELF-lifetime patch table replaces it. |
| `aiebu::elf_reader::m_patch_points` | Freed after `create_arg2patcher()` in Phase 1 | Never allocated — AIEBU builds its permanent indexed table at ELF parse time |
| Resolved key string | `std::string`, stored as `m_arg2patcher`'s inner map key (`xrt_elf.cpp:113-126`), for the ELF's whole lifetime | **Eliminated, not relocated.**  Lookup still consumes an `(arg_name, arg_index[, section_id])` view/value the caller already has (cheaper than today's concatenated string, not just equal cost), but nothing stores a resolved key — `reloc_id` is a 4-byte integer assigned once, with no backing string. |
| Name/index-to-id lookup table | `m_arg2patcher`'s inner `map<string, patcher_config>`, same purpose | AIEBU's internal table that `find()` queries — same order of magnitude as what it replaces, but **not yet measured**; count it explicitly in the Step 2.1b memory measurement, don't assume parity from this description alone. |
| Per-key sync-range list | Not stored — recomputed from `patcher_config` and synced immediately inside `patch_symbol()` | **Not stored here either** — `patch_range_view` computes the same values from the id's existing site records (offset, schema, mask) at iteration time.  No new persistent bytes. |
| Per-id max-end-offset + alignment residue | Not stored — bounds/alignment checked per site, interleaved with the write | One `uint64_t` + one small alignment-residue value per id, computed once at parse time.  The one genuinely new, small, fixed-size addition to the permanent table. |
| `module_run::m_patchers` | `map<key, symbol_patcher>` per run, lazily grown | Equivalent per-id state inside the single shared `patch_context` — same lazy-growth pattern, skipped entirely for `is_arg == false` ids |
| `symbol_patcher::patch_state::bd_data_ptrs` | `vector<uint32_t>` per patch location per run, allocated even for `is_arg == false` | Allocated only for `is_arg == true` — a reduction, not a wash |
| `m_patched_args` / `m_pending_keys` | `std::set<std::string>` per run, node + string allocation per new key, **constructed for Gen2 too** even though never read there | `std::vector<bool>` × 2 + one `uint32_t` counter per run, sized once at construction, **Gen2+ only** — node/string allocation eliminated, and Gen2 pays nothing at all now |
| `patch_context` object | N/A (`get_patcher_configs()` returns a raw pointer, no object) | One per run, held by value inside `module_run` — no separate heap allocation, and no per-ctrlpkt-BO instances |

The only genuinely new persistent bytes in this design, as currently
specified, are the per-id max-end-offset and alignment residue — a few bytes
per relocation site, fixed at parse time.  Everything else is either
eliminated outright (`m_arg2patcher`, the resolved-key string, the
`m_patched_args`/`m_pending_keys` allocations for Gen2, the `patch_context`/
`make_unique` allocation) or unchanged (lazy per-id runtime state, smaller
now because `is_arg == false` sites no longer pay for a cache they never
use).  The one line item that is *not* a design-level certainty either way
is AIEBU's own name/index-to-id lookup table — it should be the same order
of magnitude as what it replaces, but that's an expectation, not something
this description proves.  This reads as a net reduction rather than "flat or
reduced" — but it is still a design-level estimate, not a measurement; see
the Step 2.1b baseline and Step 2.1c gate below for how this gets confirmed
before the old patcher is deleted.

#### Migration path

The transition can be done incrementally with no flag day:

**Step 2.1a — Add `patch_context` to AIEBU** (aiebu `rm_elfio` branch).
Implement `patch_context` backed by the ELF-lifetime internal patch table.
Add unit tests covering all 9 patch schemas × AIE2PS and AIE4 platform
families.  AIEBU builds and tests pass.

**Status:** implemented at aiebu `7aef0b7e` (`patch_context: add AIEBU-side
patching (Step 2.1a)`).  Verified against this spec and rebuilt/retested on
Windows — builds clean, all 7 relevant ctests pass (`patch_context` +
6 `elf_reader_*`).  No regressions found relative to today's shipped
`elf_patcher.cpp`/`symbol_patcher`.  The four items below are follow-up
hardening/documentation work, not blockers for Step 2.1b:

- **Cache/restore scope wider than the sync range.** `snapshot_words()`/
  `restore_words()` cache and restore the full `patch_bytes(schema)` window
  for every site — e.g. all 10 words of a `pl_ddr_64` site when only words
  [8],[9] are ever written or synced, and the full word even for a zero-mask
  `scalar_32bit` site that writes nothing.  Confirmed this is a **faithful
  port** of today's `elf_patcher.cpp:251-264` (the cache/restore block there
  also runs unconditionally, before the `mask` check) — not a regression
  introduced by this step.  Narrowing the cached/restored range to exactly
  what's written would be a strict safety improvement (a restore can never
  revert bytes it never touched), but if adopted it must be called out as an
  **intentional divergence** from today's behavior in the Step 2.1b
  dual-write validation plan below — the "byte-identical" assertion would
  need a documented carve-out (verified via a targeted test showing the new
  behavior is strictly safer, not via diffing against old) for the
  contrived case where something else writes into the wider-but-unwritten
  portion between two patches of the same relocation.
- **ELF-backed schema coverage gap.** Confirmed empirically (instrumented
  `test_patch_context()` and ran it against all 5 patch-bearing ELF
  fixtures): only `shim_dma_base_addr` and `shim_dma_aie4_base_addr` appear
  in any of them.  The oracle-based unit tests in `patch_context_test.cpp`
  cover all 9 schemas, but synthetically — nothing proves `elf_reader.cpp`'s
  `.rela.dyn`-addend-to-schema decoding produces the other 7 schema values
  correctly from a real compiled ELF.  Needs either additional fixtures
  covering more schemas, or a documented note on which schema/platform
  pairings are architecturally unreachable and why.
- **Design-doc/implementation mismatch on `patch()`'s alignment exception
  type.** This doc's `patch()` comment above says a misaligned
  `scalar_32bit` site throws `std::out_of_range`; the implementation throws
  `std::runtime_error` (`check_alignment()` in `patch_context.cpp`) — matching
  today's legacy split (bounds failures throw `xrt_core::error` directly at
  `elf_patcher.cpp:243`; alignment failures throw a bare `std::runtime_error`
  at `elf_patcher.cpp:113-114`).  The implementation's choice is correct and
  consistent with legacy behavior; this doc's wording needs to be corrected
  to match before Step 2.1b's XRT wrapper is written against it, since XRT's
  catch clauses need to know both exception types are in play, not just
  `std::out_of_range`.
- **`patch_raw()` exception paths are untested directly.** `patch_raw()`
  already implements the right three-way contract (`nullopt` for a lookup
  miss, `std::out_of_range` for insufficient buffer, `std::runtime_error` for
  an unsupported schema or failed alignment) — confirmed by reading
  `patch_context.cpp`.  But every exception-type assertion in
  `patch_context_test.cpp` targets `patch_context::patch()`; there are no
  direct calls to `patch_raw()` in that file at all.  Add tests exercising
  all three `patch_raw()` outcomes directly, mirroring the existing `patch()`
  tests.

**Step 2.1b — Dual-write validation in XRT** (mandatory before 2.1c).
XRT calls both the old `symbol_patcher` path and the new `patch_context` path,
asserting byte-identical output at each patch location.  Gate behind a
`#ifdef XRT_PATCH_VALIDATE` build flag with zero release overhead.

**Status:** implemented (`xrt::module: add dual-write patch validation`).  Run
with `-DXRT_PATCH_VALIDATE=ON` against all available tests on Strix (STX)
and Medusa (MDS) hardware: no mismatches or errors reported, so functional
equivalence holds for everything those tests exercise.  What remains
unproven is anything they do not exercise.  Before relying on "no errors" as
the whole answer, confirm which schemas, buffer types and ctrlpkt layouts the
runs actually hit (the real-ELF fixtures available to AIEBU cover only
`shim_dma_base_addr` and `shim_dma_aie4_base_addr`; the validator does not yet
report coverage).  Any schema or multi-section ctrlpkt case those tests miss
still needs a targeted fixture or a hardware test that produces it.

The raw shim path (`module_int::patch()`, stateless `patch_symbol_raw`) is
validated the same way: with `XRT_PATCH_VALIDATE` on, each argument is also
patched by `patch_context::patch_raw()` on a copy of the buffer, and the bytes,
sync ranges, lookup result and failure kind are compared.  It is exercised by
the shim tests that call `module_int::patch()`, not by `xrt::module` runs.

Each validation point must operate on **independent buffer copies**.  The old
`symbol_patcher` path modifies the buffer in place; if both paths run on the
same mapping the second path sees an already-modified buffer and the comparison
is meaningless.  Concretely: before each patch call, `memcpy` the BO mapping
into a scratch buffer; run the new `patch_context::patch()` on the scratch copy;
compare scratch against the BO after `symbol_patcher` completes.

Coverage fixture matrix — schema × platform:

| Schema | AIE2 (gen2) | AIE2PS | AIE4 |
|---|---|---|---|
| `shim_dma_48` | ✓ | ✓ | — |
| `shim_dma_base_addr` (patch57) | — | ✓ | — |
| `shim_dma_aie4_base_addr` (patch57_aie4) | — | — | ✓ |
| `control_packet_48` | ✓ | ✓ | — |
| `control_packet_57` | — | ✓ | — |
| `control_packet_57_aie4` | — | — | ✓ |
| `address_64` | ✓ | ✓ | ✓ |
| `scalar_32bit` | ✓ | ✓ | ✓ |
| `pl_ddr_64` | — | ✓ | ✓ |

Additional required cases beyond the byte-identity check:

- **Sync ranges**: assert `patch()`'s returned `patch_range_view` yields the
  same `{offset, patch_bytes}` pairs `required_patch_bytes()` and the
  `pl_ddr_64` two-word sub-sync would produce.  Bytes equal is necessary but
  not sufficient — a correct write at the wrong offset is also wrong.  Also
  assert iterating the same id's `patch_range_view` twice, and iterating it
  from two different `patch_context` instances built from the same `elf`,
  always yields identical sequences — this is the test that would catch a
  regression toward a mutable or per-instance range list.

- **Zero-mask scalar**: `find()` returns a valid id, `patch()`'s
  `patch_range_view` is empty, `expected_patch_count()` unchanged.  The
  emptiness must come from the site's stored `mask == 0`, evaluated the same
  way on every call — not a stored "is empty" bit that could go stale.

- **All-or-nothing bounds check, O(1)**: for a multi-site id, construct a
  buffer sized to fit every site except the last; `patch()` must throw
  `std::out_of_range` **before writing the earlier sites**, and must do so
  by comparing `buf_size` against the id's precomputed max-end-offset, not
  by iterating sites to find the failure — assert this with an id that has
  enough sites that an O(N) per-call walk would be measurably different from
  an O(1) comparison (a microbenchmark, not just a correctness check).

- **Alignment validation — effective address, not base/offset independently**:
  `patch()` on a `scalar_32bit` site with a misaligned *effective* address
  (`base + offset`) must throw before writing any bytes (matches existing
  `patch32()` throw at `elf_patcher.cpp:113-114`).  Required cases, not just
  the straightforward one:
  - **Compensating offset**: a deliberately misaligned `base` (`base % 4 !=
    0`) paired with an `offset` whose residue compensates so
    `(base + offset) % 4 == 0` — `patch()` must **not** throw.  This is the
    regression test for checking base and offset independently (wrong) vs.
    their precomputed required-residue relationship (correct) — see
    "Alignment is a function of `base + offset`" above.
  - **Zero-mask, any alignment**: a zero-mask `scalar_32bit` site with a
    deliberately misaligned effective address must **not** throw — alignment
    is only checked when a write would actually happen.
  - **Multiple sites, same id, disagreeing residues**: if the ELF fixture
    tooling can produce one, assert the fallback per-site check (not just the
    O(1) aggregate path) rejects correctly.

- **Repeated updates (BD restore)**: call `patch()` twice with different `addr`
  values for an `is_arg = true` id; assert the buffer after the second call
  is identical to what a first-call with the second `addr` alone would produce.
  This validates that original BD words are restored before each re-patch.

- **`is_arg == false` allocates no BD cache**: patch an internal symbol
  (scratchpad/preempt/control-code address) repeatedly and assert no BD-word
  backup is ever allocated for it — e.g. via an instrumented allocator count,
  or by confirming the write is **not** restored before a second patch (since
  no cache means no restore, unlike the `is_arg == true` case above).

- **Legacy vs grouped ELFs**: run the matrix against both a partial (single
  ctrl-code) ELF and a grouped (multi ctrl-code) ELF to cover both
  `no_ctrl_code_id` and indexed `grp_idx` paths.

- **Multiple control-packet BOs in the same group** (Gen2+): a single group
  that contains two ctrlpkt sections (`_a` and `_b`) where the same argument
  appears in both.  Verify: both buffers are modified; `find(argnm, index,
  ctrlpkt, section_id)` returns a **distinct `reloc_id`** for `section_id ==
  "_a"` vs. `section_id == "_b"` (the two pre-resolved section ids, not
  recomputed composite strings); `expected_patch_count()` returns 2 for this
  group.  The completion-tracking half of this case is a Step 2.1c test (see
  below).

- **Raw path** (`patch_raw()`): cover at minimum one schema per bias-applies /
  bias-exempt group.  Test at the **XRT wrapper** level (`module_int::patch()`),
  not at the AIEBU API level:
  - Missing ctrl code (`grp_idx` with no buffer section): wrapper throws
    `"No control code found for given id"`.
  - Valid group but empty relocation table: wrapper throws
    `"No patcher configs found for given id"`.
  - Valid group with entries, but argument name and index both absent:
    wrapper throws `"Failed to patch " + arg_name`.
  - `patch_raw()` itself returns `std::nullopt` for a missing argument and
    does NOT throw — verify this at the AIEBU unit test level.

Cases that exercise XRT's new completion, resync and lookup-ordering code are
**not** 2.1b tests: that code does not exist until 2.1c, so 2.1b leaves it
unchanged and has nothing to verify there.  They are listed under Step 2.1c
below.

This step is **not optional** — `elf_patcher.cpp`'s own comment notes that an
unhandled schema causes "silent failure and potential memory corruption".  The
cost of skipping validation is a silently wrong device write; the cost of the
validation step is negligible.

**Step 2.1b (performance) — Capture a baseline and measure the new code in
isolation** (before 2.1c).  

*Why this step is not an old-vs-new comparison.*  The dual-write build above
runs **both** patch paths and also copies and compares every buffer, so it is
slower than either path alone by design: any timing taken in an
`XRT_PATCH_VALIDATE` build says nothing about performance.  And until Step
2.1c there is no build in which XRT uses `patch_context` by itself, so XRT
cannot yet be timed end to end with the new path.  What 2.1b can do is:

1. **Capture the baseline** of today's path, from a normal Release build
   (the flag is off by default, so this build behaves as it did before 2.1b).
2. **Measure the new code in isolation**, without a device.
3. **Agree the pass/fail thresholds in writing**, before any 2.1c number
   exists.

The old-vs-new comparison on real hardware happens at the Step 2.1c gate below.

**Pass/fail must be defined before any number is collected, not after.**  For
each metric below, write down in advance: the comparison (old vs. new,
same build/hardware/input), the threshold a regression has to exceed to
block the change (not "any difference" — measurement noise is real; e.g. "new
must be within 5% of old, or strictly better" is a defensible starting
point, adjust per metric), and how an inconclusive run is handled (re-run N
times, not wave it through).  A metric with no pre-agreed threshold is not a
gate, it's a number nobody can act on.

*What to record, and when it can be measured:*

| Metric | How | At 2.1b | At 2.1c gate |
|---|---|---|---|
| End-to-end submission latency (median and p95) | Release build, real ELF on hardware, fixed repetition count after warm-up | **Baseline only** (old path) | Compare to baseline |
| First-patch and repeated-patch latency per argument | Same runs, timed around `patch_helper()` | **Baseline only** | Compare to baseline |
| `find()` miss count per submission, and latency of one miss | Count and time lookups that return "not found"; Gen2+ multi-ctrlpkt loops produce most misses | **Baseline only** | Count must equal baseline; latency compared |
| `bo.map()` and `bo.sync()` call counts and total synced bytes per submission | Exact counts from a temporary, uncommitted counter around the calls | **Baseline only** | Must not exceed baseline |
| Lookup and write cost of the new code alone | Headless micro-benchmark: for every key of a real ELF, time old (`symbol_patcher::patch_symbol_raw` plus key building and map lookup) against new (`patch_context::find` + `patch`) on a plain buffer | **Yes** — both sides run now, no device | Not repeated |
| Retained memory: table vs `m_arg2patcher` | Build both from the same ELF's patch points under a counting allocator and compare exact byte totals (deterministic, no statistics needed) | **Yes** | Not repeated |
| ELF load time and peak heap | Time and heap high-water mark around `xrt::elf` construction.  AIEBU, built with `AIEBU_PATCH_CONTEXT`, no longer builds the transitional patch-point map, so expect the load peak to be lower than with both built: on the five largest ELFs available that map is 0.25 to 5.6 MB (single measurement) | **Baseline only** | Compare to baseline |
| Per-run heap | Retained and peak heap of each `module_run`: the two Gen2+ completion bitmaps (about R/4 bytes for R relocations) and the descriptor caches, for a sparse run and a fully patched run, with several runs sharing one `aiebu::elf` | **Baseline only** | Compare to baseline |
| Completion-check cost on a single-argument update inside a large group (Gen2+) | Only meaningful once the O(1) counter exists | Not possible | Compare to baseline |

*How to take the baseline.*  Use one machine and one Release build with
`XRT_PATCH_VALIDATE` left off.  Record the XRT and AIEBU commit ids, the
compiler and build type, and the CPU frequency policy next to the numbers.
Run each ELF in the matrix below with a stated warm-up and repetition count
and keep the raw samples, not just the summary.  Do not rebuild with a
different compiler or flags between the baseline and the 2.1c gate: the
comparison is only valid on the same build configuration.

*Matrix* (used for every row above that needs an ELF): a small ELF (few
arguments, one ctrl-code), a relocation-heavy ELF (many arguments, many sites
per argument), a grouped ELF with multiple ctrlpkt BOs per group, a **sparse
run** (touches a small fraction of a large group's arguments, to the extent
the completion semantics allow), a **single-argument re-patch inside a large
group** across repeated submissions, and several `module_run`s sharing one
`aiebu::elf`.

**Step 2.1c gate (before 2.1d) — Old-vs-new on hardware.**  After the cutover
in 2.1c, build Release with the same compiler and flags as the baseline, run
the same matrix on the same machine, and compare every "Compare to baseline"
row against its pre-agreed threshold.  Compare two separate builds — the
baseline build and the cutover build — not one binary with both paths
compiled in, because the dual-path code's presence (larger binary, extra
branches, icache pressure) can skew a measurement meant to show what the new
path costs alone.  The old code is still in the tree until 2.1d, so a
regression is handled by reverting the single cutover commit, not by
repairing a half-deleted patcher.  If any metric regresses past its
threshold that is a blocker for 2.1d, not a note for later.

**Step 2.1c — Switch XRT to `patch_context` exclusively**.
Remove `symbol_patcher` calls from `xrt_module.cpp`.  Remove `m_arg2patcher`,
`m_patcher_configs`, and `m_patchers` from `elf_impl` and `module_run`.
`m_first_patch` and `m_dirty` **stay in XRT** — they are BO sync state, not
patching state.  `m_patched_args`/`m_pending_keys` are replaced by the
`std::vector<bool>` completion/pending tracking described above, sized from
`patch_context::expected_patch_count()` — also owned by XRT, not AIEBU.

**Status:** implemented as a single cutover change, so it can be reverted as one
unit if the Step 2.1c gate fails.
- `symbol_patcher`, `m_arg2patcher`, `m_patcher_configs`, `m_patchers` and
  `m_patched_args` are gone from `xrt_module.cpp`, `elf_int.h` and `xrt_elf.cpp`.
  `module_run` holds an `aiebu::patch_context` by value; `patch_helper()` finds
  the relocation, maps the buffer only on a hit, patches, and syncs the reported
  ranges.
- Gen2+ completion is `completion_tracker` (`elf_patch_tracker.h`); Gen2 keeps
  none.  Each ctrlpkt section's id is worked out once when its buffer is created.
- The raw shim (`module_int::patch()`) now uses `patch_context::patch_raw()` and
  keeps its three error messages and the bounds error type.
- The 2.1b dual-write validator and its `XRT_PATCH_VALIDATE` option are removed:
  it compared against the legacy patcher, which no longer runs.  Builds from the
  commit before the cutover still have it, and are the source of the baseline.
- XRT no longer uses any of the transitional patch-point API, and `elf_impl` no
  longer calls `clear_patch_points()`.  XRT builds AIEBU with `AIEBU_PATCH_CONTEXT`,
  which builds the relocation table and not the patch-point map, so there is no
  map to free.

Behaviour that differs from before, all intended:
- `sync_if_dirty()` uploads whole buffers first (first run, or after a failed
  sync) and checks completion afterwards, so an incomplete run now uploads and
  then throws.
- `m_dirty` is set as soon as a buffer is written, before its ranges are synced.
- Two ctrlpkt sections carrying the same argument are counted as two relocations,
  where the old bookkeeping merged them.
- The debug "Patched ..." message names the ctrlpkt argument without its section
  suffix.

**Observations from review of Step 2.1c — not changed.**  Each of these also
holds for the legacy patcher or is an error-path cost, so none was worked around
in the cutover.  Revisit them only if they show up in practice.
- *Overlapping descriptor windows.*  The legacy patcher synced each site right
  after writing it.  Now every site is patched first and the reported ranges are
  synced afterwards, and a re-patch restores each site's whole descriptor window
  (as the legacy patcher did).  If two sites of one relocation have overlapping
  windows, a later restore could overwrite an earlier site's new words in the host
  buffer before they are synced, so a stale address could reach the device.  The
  host bytes are the same as legacy; the device bytes differ.  A scan of about 40
  real ELFs (up to 63,000 sites) found no overlapping windows.  If one appears,
  either restore only the words an encoder writes or sync per site.
- *Failure part way through one argument.*  An argument is written into every
  buffer it appears in (ctrltext, pad, each ctrlpkt).  If syncing one fails, the
  update stops there, leaving some buffers with the new address and others with
  the old.  The legacy code stopped at the same point; `set_arg()` throws to the
  caller either way.  The recovery upload then sends the host buffers as they are.
- *Zero patch hits skip the Gen2+ completeness check.*  If the ELF has
  relocations but none is patched, `m_dirty` stays false and the first submission
  uploads and returns without checking.  Inherited from the legacy code.
  Checking regardless of `m_dirty` would reject runs that succeed today, so it
  needs a decision and a hardware run of its own.
- *Sparse first run.*  An incomplete Gen2+ run now uploads its buffers and then
  throws, where the legacy code threw first.  Error path only.  A counter of
  relocations that are patched or pending would let the check come first.
- *Test coverage.*  The completion tracker and `sync_patch_ranges()` were checked
  with throwaway tests that are not in the repository.  No test drives a real
  `module_run` through an injected sync failure, the find-before-map call count,
  or two ctrlpkt sections carrying one argument.  Available real ELFs use schemas
  2, 4, 5 and 6 only and none has a ctrlpkt relocation.

**Step 2.1c required tests** — these cover the bookkeeping that 2.1c replaces, and
must pass before the Step 2.1c gate:

- **Completion check is O(1), not a scan** (Gen2+): construct a group with a
  large number of relocation ids; re-patch a *single* already-completed
  argument on a later submission and assert `sync_if_dirty()`'s completion
  check does not scan the full id set — instrument or benchmark
  `mark_patched()`/the completion comparison directly, not just correctness.
  Also assert re-patching an already-completed id does **not** increment
  `m_patched_count` a second time (the false→true transition guard).  Include
  a **sparse run** (only a few of many ids ever touched before the group
  naturally fails completion) to confirm the counter, not a full scan, is
  what's compared.

- **Gen2 allocates no completion state**: construct a Gen2 `module_run` and
  assert no `std::vector<bool>` completion/pending storage is allocated for
  it at all — Gen2 has no completion check and should pay nothing for one.

- **Find-before-map ordering** (Gen2+): construct a group with N ctrlpkt
  sections where a given argument resolves in exactly one of them.  Assert
  `find()` is called against all N candidates but `bo.map()`/`patch()` is
  only reached for the one that resolves — instrument or mock `xrt::bo::map`
  to count calls, and assert the count equals 1, not N, for that argument.
  This is the regression test for the map-before-lookup ordering problem the
  single-call `patch(buf, ...)` design had.

- **Multiple control-packet BOs in the same group, completion** (Gen2+): with
  two ctrlpkt sections (`_a` and `_b`) carrying the same argument,
  `mark_patched()` on both ids brings `m_patched_count` to 2.  Today's code
  collapses them into one `m_patched_args` entry (it strips `sym_name` before
  inserting) and would fail the completion check; the new tracking must count
  them separately.

- **Sync-failure recovery** (validate both failure modes):
  - New id, sync fails mid-range: verify `m_needs_full_resync` is set,
    next `sync_if_dirty()` does full upload before the completion check,
    and the id is counted after recovery.
  - Previously-completed id, sync fails on re-patch: verify submission is
    blocked (full resync runs) even though the id was already marked
    patched from a prior run.

**Step 2.1d — Delete `elf_patcher.h` and `elf_patcher.cpp`** from XRT.

Checked against the code after the 2.1c cutover, by compiling with both files
removed: `symbol_patcher`, `patcher_config`, `patch_config`, `patch_state`,
`symbol_type`, `generate_key_string()` and `required_patch_bytes()` have no
remaining users, which is nearly all of the two files.  Four things are still
used and move first (see the checklist).

Checklist:
- **No `xrt_core::elf_patcher` namespace is kept.**  Use `aiebu::elf::buf_type`
  directly, so there is one enum and the ten `static_assert`s and `to_aiebu()`
  cast go away.  `module_int.h` signatures take `aiebu::elf::buf_type`; the
  XRT-MCDM shim test, which spells `xrt_core::elf_patcher::buf_type`, must adopt it
  when it moves to a newer XRT (the underlying type changes from `int` to
  `uint32_t`, so rebuild it together with XRT).
- **Three helpers move into `xrt_module.cpp`** (anonymous namespace), their only
  user: `section_names` with `get_section_name()` (the debug log),
  `get_symbol_name_from_section_name()` (ctrlpkt buffer creation) and
  `get_ddr_aie_addr_offset()` (the DDR bias passed to `patch_context`; no longer
  needs to be inline).
- **`elf_patch_tracker.h`** moves from `xrt_core::elf_patcher` to
  `xrt_core::elf_int`.
- **Update the includes:** drop `elf_patcher.h` from `elf_int.h`, `xrt_module.cpp`
  and `xrt_elf.cpp`.
- Remove `elf_patcher.cpp` from the source list in
  `src/runtime_src/core/common/api/CMakeLists.txt`.
- **Keep** the `get_patch_buf_size()` and `patch()` shim entry points in
  `module_int.h`.  They are `XRT_CORE_COMMON_EXPORT` APIs with a downstream
  caller: the XRT-MCDM shim test (`tests/mcdm/shim_test/exec_buf.h`) calls
  `module_int::patch()`.  Their implementation already calls
  `patch_context::patch_raw()` (done in 2.1c), so nothing is left to migrate.  That
  test uses an older four-argument form the current header no longer has, and its
  XRT pin predates this work; it must adopt the current signature when it moves to
  a newer XRT, whatever happens here.
- Remove `get_patch_points()` and `clear_patch_points()` from `aiebu::elf`.
- Remove the `AIEBU_PATCH_CONTEXT` CMake option from AIEBU and from XRT's
  `core/common/CMakeLists.txt`; the relocation table is then always built.  Until
  then the option chooses which one way of patching AIEBU builds: on, the
  relocation table behind `patch_context` and not the patch points; off, the patch
  points and not the table.  Either way a program pays for only one, so an older
  XRT works with this AIEBU at no extra cost.  It is on by default only when AIEBU
  is the top-level project, and XRT turns it on.
- Pin the XRT submodule pointer to the AIEBU revision that includes the
  `patch_context` implementation.
- Remove the AIEBU reader tests guarded by `#ifndef AIEBU_PATCH_CONTEXT` in
  `elf_reader_test.cpp`: `test_patch_points()`, `test_clear_patch_points()` and
  `test_pdi_symbols_crosscheck()`.  The last compares `get_pdi_symbols()` with the
  PDI patch points, so it needs rewriting against something else, not just
  removing.  They only run in a build with the option off.
- Update the AIEBU comments that name XRT's `elf_patcher` once it is gone: in
  `elf.h` (the `symbol_type` and `generate_key_string` mentions), in
  `elf_reader.cpp` (the `generate_key_string` mention and "matching
  `xrt_core::elf_patcher` convention") and in `patch_context_test.cpp` (the
  oracle comment).  The mentions of `buf_type` and
  `get_symbol_name_from_section_name` stay correct, since both remain in that
  namespace.

**Exit criterion:** `elf_patcher.h` does not exist in XRT.  `get_patch_points()`
does not exist in `aiebu::elf`.  All existing module tests pass.

---

**Phase 2 exit criteria (scope of this document):**  
Steps 2.1 and 2.3 are the Phase 2 deliverables.  §2.2 (buffer assembly) and
§2.4 (`elf_impl` reduction) are explicitly deferred to separate design documents.
Phase 2 is complete when:
- `elf_patcher.h` / `elf_patcher.cpp` do not exist in XRT.
- `get_patch_points()` / `clear_patch_points()` do not exist in `aiebu::elf`.
- `module_int.h` shim entry points call `patch_context`, not `elf_patcher`.
- `xrt::elf::platform` value parity is enforced by `static_assert` in `elf_int.h`.
- All existing module and shim tests pass on AIE2, AIE2PS, and AIE4.
- The Step 2.1b baseline was captured and the Step 2.1c gate has run — the
  baseline build and the cutover build, same compiler, flags and machine,
  pre-agreed thresholds, against the small / relocation-heavy / multi-ctrlpkt /
  sparse-run / single-argument-in-large-group / multi-run-per-ELF matrix — and
  no metric (submission and per-argument patch latency, `find()` miss count and
  miss latency, `bo.map()` / `bo.sync()` counts and synced bytes, ELF load time
  and heap, retained memory, Gen2+ completion-check cost) regressed past its
  threshold.  This is a functional-test pass **plus** a measured-parity gate,
  not either alone.

### 2.2 — Buffer assembly migration (requires separate design)

**Scope note:** Moving patching (Step 2.1) is a contained change — AIEBU
replaces XRT's descriptor write functions while XRT retains full ownership of
BO allocation, mapping, and sync.  Moving buffer *assembly* is a significantly
larger change: `module_run` currently manages four independent BOs per run
(`m_instr_bo`, `m_ctrlpkt_bo`, `m_preempt_save_bo`, `m_preempt_restore_bo`),
each filled from named ELF sections with separate lifecycles, sync policies,
and patch targets.  Replacing that with AIEBU-assembled payloads touches the
BO allocation strategy, the ERT command layout, and potentially the kernel
launch path.  This step warrants its own design document with the same level
of detail as Section 2.1 above before implementation begins.

**Note:** The `module_config` variant, `buf` struct, and `ctrlcode`/`instr_buf`
scaffolding mentioned in older versions of this section have already been
removed as part of Phase 1 implementation (see §1 implementation notes).  The
follow-on design should start from the current Phase 1 baseline and cover the
work that actually remains:

- **Gen2+ column concatenation** (`xrt_module.cpp:998`): `module_run` currently
  iterates over column ctrl-code buffers and assembles them into a single BO.
  This assembly step is a candidate for AIEBU ownership.
- **Per-control-packet BO setup**: Gen2+ uses `m_ctrlpkt_bos` — a map of
  individually-allocated BOs, one per ctrlpkt section.  Moving their
  construction and population to AIEBU changes the BO lifecycle model.
- **ERT command layout**: payload offsets embedded in the ERT command depend
  on the assembled buffer layout and cannot move to AIEBU without co-designing
  the layout contract.

### 2.3 — `xrt::elf::platform` stays independent, values asserted

`xrt::elf::platform` (`xrt_elf.h:233`) is part of XRT's installed public API.
Replacing it with:

```cpp
using platform = aiebu::elf::platform;
```

would pull `<aiebu/elf.h>` into every downstream application that includes
`<xrt/xrt_elf.h>`, leaking an AIEBU implementation header through XRT's
installed surface.  This breaks the dependency boundary that AIEBU is designed
to enforce.

Instead `xrt::elf::platform` remains an independent `enum class`:

```cpp
// xrt_elf.h — unchanged enum, values guaranteed to match aiebu::elf::platform
enum class platform : uint8_t { ... };
```

The relationship is enforced by compile-time assertions in a non-installed
internal header:

```cpp
// elf_int.h (internal, never installed)
static_assert(static_cast<uint8_t>(xrt::elf::platform::aie2ps) ==
              static_cast<uint8_t>(aiebu::elf::platform::aie2ps));
static_assert(static_cast<uint8_t>(xrt::elf::platform::aie4) ==
              static_cast<uint8_t>(aiebu::elf::platform::aie4));
// ... one per enumerator
```

Conversion between the two types uses `static_cast<uint8_t>` round-trips —
the asserts make these casts safe.  No new API surface is added; no AIEBU
header is exposed through XRT's public install tree.

### 2.4 — `elf_impl` is reduced to an adapter

After phases 2.1–2.3, `elf_impl` retains only:

- `get_ert_opcode()` — maps `aiebu::elf::platform` to `ert_cmd_opcode` (XRT
  driver ABI, cannot move to AIEBU)
- `get_kernel_properties_and_args()` — bridges `aiebu::elf::kernel` to
  `xrt_core::xclbin::kernel_properties` (xclbin type, cannot move to AIEBU)
- Construction and forwarding to `aiebu::elf`

At this point `elf_impl` is ~50 lines.

---

## Phase 3 — `xrt::elf = aiebu::elf` (optional / long-term)

Once `elf_impl` is only an adapter for `ert_cmd_opcode` and the xclbin bridge,
evaluate whether `xrt::elf` can become a direct type alias for `aiebu::elf` with
the two XRT-specific concerns handled at the `xrt_kernel.cpp` / `xrt_module.cpp`
call sites directly.  This phase requires AIEBU to commit to a stable ABI for
`aiebu::elf`, which is a separate AIEBU decision.
