#!/usr/bin/env python3
"""Generate the guest vulkan-1.dll thunk table from the Vulkan registry.

Usage: tools/vulkan/gen_vulkan.py VK_XML OUT_INC
       tools/vulkan/gen_vulkan.py VK_XML --layout-check OUT_C

VK_XML is the Khronos Vulkan API registry (vk.xml, Apache-2.0 OR MIT) from
https://github.com/KhronosGroup/Vulkan-Headers; scripts/win64/fetch-moltenvk.sh
pins the version that matches the MoltenVK release. Only type, member and
parameter metadata is read. Every line of the output is produced here.

Windows x64 (LLP64) and Darwin AArch64 lay out every Vulkan structure the
same way: Vulkan uses fixed-width integers, 32-bit enums, 64-bit pointers
and size_t, and natural alignment. The only difference a guest structure
carries is that its pointers are guest virtual addresses. The generated
code therefore copies each structure that contains pointers and rewrites
those pointers in place (see vulkan.cpp, class Ctx):

* `x.next` walks a pNext chain by sType and converts every known element.
* `x.structs` / `x.data` convert arrays with a registry length.
* `x.string` / `x.strings` copy NUL-terminated names.
* Output structures are written back without touching guest pointers.

--layout-check writes a C file of static assertions that compares the sizes
and member offsets computed here with a real vulkan_core.h.
"""
import re
import sys
import xml.etree.ElementTree as ET

# Extensions MoltenVK 1.4.2 advertises on macOS (instance and device), plus
# the Windows surface that the guest sees in place of the Metal surface.
# Commands and structures of other extensions are not generated; unknown
# sTypes are dropped from pNext chains at run time.
EXTENSIONS = set("""
VK_KHR_device_group_creation VK_KHR_external_fence_capabilities VK_KHR_external_memory_capabilities
VK_KHR_external_semaphore_capabilities VK_KHR_get_physical_device_properties2 VK_KHR_get_surface_capabilities2
VK_KHR_surface VK_KHR_surface_maintenance1 VK_KHR_surface_protected_capabilities VK_EXT_debug_report
VK_EXT_debug_utils VK_EXT_headless_surface VK_EXT_layer_settings VK_EXT_surface_maintenance1
VK_EXT_swapchain_colorspace VK_KHR_win32_surface VK_EXT_metal_surface
VK_AMD_gpu_shader_half_float VK_AMD_negative_viewport_height VK_AMD_shader_image_load_store_lod
VK_AMD_shader_trinary_minmax VK_EXT_4444_formats VK_EXT_buffer_device_address VK_EXT_calibrated_timestamps
VK_EXT_debug_marker VK_EXT_depth_clip_control VK_EXT_descriptor_indexing VK_EXT_extended_dynamic_state
VK_EXT_extended_dynamic_state2 VK_EXT_extended_dynamic_state3 VK_EXT_external_memory_host
VK_EXT_fragment_shader_interlock VK_EXT_global_priority VK_EXT_global_priority_query VK_EXT_hdr_metadata
VK_EXT_host_image_copy VK_EXT_host_query_reset VK_EXT_image_2d_view_of_3d VK_EXT_image_robustness
VK_EXT_index_type_uint8 VK_EXT_inline_uniform_block VK_EXT_line_rasterization VK_EXT_load_store_op_none
VK_EXT_memory_budget VK_EXT_pipeline_creation_cache_control VK_EXT_pipeline_creation_feedback
VK_EXT_pipeline_robustness VK_EXT_post_depth_coverage VK_EXT_private_data VK_EXT_robustness2
VK_EXT_sample_locations VK_EXT_scalar_block_layout VK_EXT_separate_stencil_usage VK_EXT_shader_atomic_float
VK_EXT_shader_demote_to_helper_invocation VK_EXT_shader_stencil_export VK_EXT_shader_subgroup_ballot
VK_EXT_shader_subgroup_vote VK_EXT_shader_viewport_index_layer VK_EXT_subgroup_size_control
VK_EXT_swapchain_maintenance1 VK_EXT_texel_buffer_alignment VK_EXT_texture_compression_astc_hdr
VK_EXT_tooling_info VK_EXT_vertex_attribute_divisor VK_GOOGLE_display_timing VK_IMG_format_pvrtc
VK_INTEL_shader_integer_functions2 VK_KHR_16bit_storage VK_KHR_8bit_storage VK_KHR_bind_memory2
VK_KHR_buffer_device_address VK_KHR_calibrated_timestamps VK_KHR_copy_commands2 VK_KHR_create_renderpass2
VK_KHR_dedicated_allocation VK_KHR_deferred_host_operations VK_KHR_depth_stencil_resolve
VK_KHR_descriptor_update_template VK_KHR_device_group VK_KHR_driver_properties VK_KHR_dynamic_rendering
VK_KHR_dynamic_rendering_local_read VK_KHR_external_fence VK_KHR_external_memory VK_KHR_external_semaphore
VK_KHR_format_feature_flags2 VK_KHR_fragment_shader_barycentric VK_KHR_get_memory_requirements2
VK_KHR_global_priority VK_KHR_image_format_list VK_KHR_imageless_framebuffer VK_KHR_incremental_present
VK_KHR_index_type_uint8 VK_KHR_line_rasterization VK_KHR_load_store_op_none VK_KHR_maintenance1
VK_KHR_maintenance2 VK_KHR_maintenance3 VK_KHR_maintenance4 VK_KHR_maintenance5 VK_KHR_maintenance6
VK_KHR_maintenance7 VK_KHR_maintenance8 VK_KHR_maintenance9 VK_KHR_map_memory2 VK_KHR_multiview
VK_KHR_portability_subset VK_KHR_present_id VK_KHR_present_id2 VK_KHR_present_wait VK_KHR_present_wait2
VK_KHR_push_descriptor VK_KHR_relaxed_block_layout VK_KHR_robustness2 VK_KHR_sampler_mirror_clamp_to_edge
VK_KHR_sampler_ycbcr_conversion VK_KHR_separate_depth_stencil_layouts VK_KHR_shader_draw_parameters
VK_KHR_shader_expect_assume VK_KHR_shader_float16_int8 VK_KHR_shader_float_controls
VK_KHR_shader_float_controls2 VK_KHR_shader_fma VK_KHR_shader_integer_dot_product
VK_KHR_shader_maximal_reconvergence VK_KHR_shader_non_semantic_info VK_KHR_shader_relaxed_extended_instruction
VK_KHR_shader_subgroup_extended_types VK_KHR_shader_subgroup_rotate VK_KHR_shader_subgroup_uniform_control_flow
VK_KHR_shader_terminate_invocation VK_KHR_spirv_1_4 VK_KHR_storage_buffer_storage_class VK_KHR_swapchain
VK_KHR_swapchain_maintenance1 VK_KHR_swapchain_mutable_format VK_KHR_synchronization2
VK_KHR_timeline_semaphore VK_KHR_uniform_buffer_standard_layout VK_KHR_variable_pointers
VK_KHR_vertex_attribute_divisor VK_KHR_vulkan_memory_model VK_KHR_zero_initialize_workgroup_memory
VK_NV_fragment_shader_barycentric
""".split())

# Extensions DXVK and vkd3d-proton probe for. MoltenVK lacks them, but their
# feature and property structures may still appear in a guest pNext chain.
# Only structures are generated for these; the host ignores unknown sTypes.
STRUCT_ONLY = set("""
VK_EXT_transform_feedback VK_EXT_depth_clip_enable VK_EXT_custom_border_color VK_EXT_conservative_rasterization
VK_EXT_attachment_feedback_loop_layout VK_EXT_border_color_swizzle VK_EXT_depth_bias_control
VK_EXT_graphics_pipeline_library VK_EXT_memory_priority VK_EXT_pageable_device_local_memory
VK_EXT_multi_draw VK_EXT_non_seamless_cube_map VK_EXT_shader_module_identifier VK_EXT_mutable_descriptor_type
VK_VALVE_mutable_descriptor_type VK_EXT_fragment_shader_interlock VK_KHR_pipeline_library
VK_EXT_shader_image_atomic_int64 VK_KHR_shader_atomic_int64 VK_EXT_descriptor_buffer VK_EXT_depth_clamp_zero_one
VK_KHR_present_id VK_EXT_swapchain_maintenance1 VK_EXT_full_screen_exclusive VK_KHR_draw_indirect_count
VK_EXT_attachment_feedback_loop_dynamic_state VK_EXT_shader_object VK_EXT_line_rasterization
VK_KHR_fragment_shading_rate VK_EXT_fragment_density_map VK_NV_device_generated_commands
VK_KHR_shader_float_controls2 VK_EXT_image_sliced_view_of_3d VK_KHR_compute_shader_derivatives
VK_NV_compute_shader_derivatives VK_KHR_shader_quad_control VK_EXT_shader_replicated_composites
VK_KHR_cooperative_matrix VK_NV_cooperative_matrix VK_EXT_zero_initialize_device_memory
VK_EXT_image_compression_control VK_EXT_memory_budget VK_EXT_device_fault VK_EXT_device_address_binding_report
VK_EXT_shader_float8 VK_KHR_shader_bfloat16 VK_KHR_unified_image_layouts VK_EXT_depth_clamp_control
VK_KHR_maintenance10 VK_EXT_primitive_topology_list_restart VK_EXT_primitives_generated_query
VK_EXT_rasterization_order_attachment_access VK_ARM_rasterization_order_attachment_access
VK_AMD_device_coherent_memory VK_AMD_shader_core_properties VK_AMD_shader_core_properties2
VK_NV_raw_access_chains VK_EXT_dynamic_rendering_unused_attachments VK_EXT_legacy_vertex_attributes
VK_KHR_pipeline_binary VK_EXT_physical_device_drm VK_EXT_pci_bus_info VK_KHR_present_mode_fifo_latest_ready
VK_EXT_present_mode_fifo_latest_ready VK_KHR_shader_untyped_pointers VK_EXT_shader_64bit_indexing
VK_NV_optical_flow VK_KHR_ray_query VK_KHR_acceleration_structure VK_KHR_ray_tracing_pipeline
VK_KHR_ray_tracing_maintenance1 VK_KHR_ray_tracing_position_fetch VK_EXT_opacity_micromap
VK_EXT_mesh_shader VK_NV_mesh_shader VK_EXT_shader_atomic_float2 VK_EXT_image_view_min_lod
VK_EXT_ycbcr_image_arrays VK_EXT_external_memory_dma_buf VK_EXT_frame_boundary VK_KHR_present_wait
VK_NV_low_latency2 VK_EXT_hdr_metadata VK_AMD_anti_lag VK_EXT_nested_command_buffer
VK_KHR_depth_clamp_zero_one VK_EXT_shader_demote_to_helper_invocation VK_EXT_image_2d_view_of_3d
VK_KHR_shader_relaxed_extended_instruction VK_EXT_vertex_input_dynamic_state VK_EXT_color_write_enable
VK_EXT_provoking_vertex VK_KHR_maintenance7 VK_EXT_conditional_rendering VK_EXT_shader_subgroup_ballot
""".split())

# Platform and opaque types that may appear in generated structures.
PLATFORM = {
    "HINSTANCE": ("ptr", 8), "HWND": ("ptr", 8), "HMONITOR": ("ptr", 8), "HANDLE": ("ptr", 8),
    "DWORD": ("u32", 4), "LPCWSTR": ("ptr", 8), "SECURITY_ATTRIBUTES": ("opaque", 0),
}
BASE = {
    "void": ("void", 0), "char": ("i8", 1), "float": ("f32", 4), "double": ("f64", 8),
    "int8_t": ("i8", 1), "uint8_t": ("u8", 1), "int16_t": ("i16", 2), "uint16_t": ("u16", 2),
    "int32_t": ("i32", 4), "uint32_t": ("u32", 4), "int64_t": ("i64", 8), "uint64_t": ("u64", 8),
    "size_t": ("u64", 8), "int": ("i32", 4),
}
CTYPE = {"i8": "std::int8_t", "u8": "std::uint8_t", "i16": "std::int16_t", "u16": "std::uint16_t",
         "i32": "std::int32_t", "u32": "std::uint32_t", "i64": "std::int64_t", "u64": "std::uint64_t",
         "f32": "float", "f64": "double"}

# Function pointer members that the runtime bridges to guest code.
CALLBACKS = {
    ("VkDebugUtilsMessengerCreateInfoEXT", "pfnUserCallback"): "Callback::DebugUtils",
    ("VkDebugReportCallbackCreateInfoEXT", "pfnCallback"): "Callback::DebugReport",
}
# void* members that the implementation passes back without dereferencing.
OPAQUE_POINTERS = {"pUserData"}


# Core features: VK_VERSION_1_x, or its BASE/COMPUTE/GRAPHICS parts.
VERSION = re.compile(r"VK_(BASE_|COMPUTE_|GRAPHICS_)?VERSION_1_[0-4]$")


def text(node):
    return "".join(node.itertext()).strip()


def vulkan_api(node):
    api = node.get("api")
    return api is None or "vulkan" in api.split(",")


class Registry:
    def __init__(self, path):
        self.root = ET.parse(path).getroot()
        self.constants = {}
        for enums in self.root.findall("enums"):
            if enums.get("name") == "API Constants":
                for e in enums.findall("enum"):
                    if e.get("value"):
                        v = e.get("value").replace("U", "").replace("L", "").strip("()")
                        try:
                            self.constants[e.get("name")] = int(v, 0)
                        except ValueError:
                            pass
                for e in enums.findall("enum"):
                    if e.get("alias"):
                        self.constants[e.get("name")] = self.constants.get(e.get("alias"))
        self.types = {}      # name -> element
        self.aliases = {}
        for t in self.root.find("types").findall("type"):
            if not vulkan_api(t):
                continue
            name = t.get("name") or (t.find("name").text if t.find("name") is not None else None)
            if not name and t.find("proto/name") is not None:
                name = t.find("proto/name").text  # function pointer types
            if not name:
                continue
            if t.get("alias"):
                self.aliases[name] = t.get("alias")
                continue
            self.types[name] = t
        self.enum64 = {e.get("name") for e in self.root.findall("enums") if e.get("bitwidth") == "64"}
        self.stype_values = {}
        self.enum_values = {}
        for enums in self.root.findall("enums"):
            if enums.get("name") == "VkStructureType":
                for e in enums.findall("enum"):
                    if e.get("value"):
                        self.stype_values[e.get("name")] = int(e.get("value"), 0)
        # Extension enum values: 1000000000 + (number - 1) * 1000 + offset.
        def ext_enums(parent, number):
            for req in parent.findall("require"):
                if not vulkan_api(req):
                    continue
                for e in req.findall("enum"):
                    if e.get("extends") != "VkStructureType":
                        continue
                    if e.get("offset") is not None:
                        num = int(e.get("extnumber") or number)
                        v = 1000000000 + (num - 1) * 1000 + int(e.get("offset"))
                        if e.get("dir") == "-":
                            v = -v
                        self.stype_values[e.get("name")] = v
                    elif e.get("value") is not None:
                        self.stype_values[e.get("name")] = int(e.get("value"), 0)
                    elif e.get("alias") is not None:
                        self.stype_aliases[e.get("name")] = e.get("alias")
        self.stype_aliases = {}
        for f in self.root.findall("feature"):
            ext_enums(f, None)
        for x in self.root.find("extensions").findall("extension"):
            ext_enums(x, x.get("number"))
        for a, b in self.stype_aliases.items():
            if b in self.stype_values:
                self.stype_values[a] = self.stype_values[b]
        self.commands = {}
        self.command_aliases = {}
        for c in self.root.find("commands").findall("command"):
            if not vulkan_api(c):
                continue
            if c.get("alias"):
                self.command_aliases[c.get("name")] = c.get("alias")
                continue
            self.commands[c.find("proto").find("name").text] = c
        self.layouts = {}

    def resolve(self, name):
        seen = 0
        while name in self.aliases and seen < 8:
            name, seen = self.aliases[name], seen + 1
        return name

    # Return (kind, size, align) for a non-pointer type name.
    def scalar(self, name):
        name = self.resolve(name)
        if name in BASE:
            k, s = BASE[name]
            return k, s, max(s, 1)
        if name in PLATFORM:
            k, s = PLATFORM[name]
            return k, s, max(s, 1)
        t = self.types.get(name)
        if t is None:
            return None
        cat = t.get("category")
        if cat == "handle":
            disp = t.find("type").text == "VK_DEFINE_HANDLE"
            return ("dispatch" if disp else "handle"), 8, 8
        if cat == "enum":
            return ("u64" if name in self.enum64 else "i32"), (8 if name in self.enum64 else 4), (8 if name in self.enum64 else 4)
        if cat == "bitmask":
            base = t.find("type").text
            return ("u64", 8, 8) if base == "VkFlags64" else ("u32", 4, 4)
        if cat == "basetype":
            inner = t.find("type")
            src = text(t)
            if inner is not None and inner.text in BASE:
                k, s = BASE[inner.text]
                if "*" in src:
                    return "ptr", 8, 8
                return k, s, s
            if "*" in src.split("#else")[-1]:
                return "ptr", 8, 8
            return "opaque", 0, 1
        if cat == "funcpointer":
            return "pfn", 8, 8
        if cat in ("struct", "union"):
            lay = self.layout(name)
            if lay is None:
                return None
            return cat, lay["size"], lay["align"]
        return None

    def members(self, name):
        out = []
        for m in self.types[name].findall("member"):
            if not vulkan_api(m):
                continue
            mtype = m.find("type").text
            mname = m.find("name").text
            src = "".join(m.itertext())
            src = src.split("//")[0]
            comment = m.find("comment")
            if comment is not None:
                src = src.replace(comment.text or "", "")
            after = src.split(mname, 1)[1]
            before = src.split(mname, 1)[0]
            ptrs = before.count("*")
            const = before.strip().startswith("const")
            dims = []
            for d in re.findall(r"\[([^\]]+)\]", after):
                d = d.strip()
                dims.append(int(d) if d.isdigit() else self.constants[d])
            bits = None
            mb = re.match(r"\s*:\s*(\d+)", after)
            if mb:
                bits = int(mb.group(1))
            out.append(dict(type=mtype, name=mname, ptrs=ptrs, const=const, dims=dims, bits=bits,
                            len=m.get("altlen") or m.get("len"), values=m.get("values"),
                            optional=m.get("optional")))
        return out

    def layout(self, name):
        name = self.resolve(name)
        if name in self.layouts:
            return self.layouts[name]
        self.layouts[name] = None  # recursion guard
        t = self.types.get(name)
        if t is None or t.get("category") not in ("struct", "union"):
            return None
        union = t.get("category") == "union"
        offset, align, size = 0, 1, 0
        fields = []
        bit_unit = None  # (offset, used bits) of the current 32-bit bitfield unit
        for m in self.members(name):
            if m["ptrs"]:
                kind, msize, malign = "pointer", 8, 8
            else:
                sc = self.scalar(m["type"])
                if sc is None or (sc[0] == "opaque"):
                    self.layouts[name] = None
                    return None
                kind, msize, malign = sc
            count = 1
            for d in m["dims"]:
                count *= d
            if m["bits"] is not None and not union:
                if bit_unit is None or bit_unit[1] + m["bits"] > 32:
                    offset = (offset + 3) & ~3
                    bit_unit = [offset, 0]
                    offset += 4
                    align = max(align, 4)
                bit_unit[1] += m["bits"]
                fields.append(dict(m, kind=kind, offset=bit_unit[0], size=0, count=1))
                continue
            bit_unit = None
            if union:
                fields.append(dict(m, kind=kind, offset=0, size=msize, count=count))
                size = max(size, msize * count)
                align = max(align, malign)
                continue
            offset = (offset + malign - 1) & ~(malign - 1)
            fields.append(dict(m, kind=kind, offset=offset, size=msize, count=count))
            offset += msize * count
            align = max(align, malign)
        if not union:
            size = offset
        size = (size + align - 1) & ~(align - 1)
        lay = dict(name=name, size=size, align=align, fields=fields, union=union,
                   returnedonly=t.get("returnedonly") == "true", extends=t.get("structextends"))
        stype = next((f["values"] for f in fields if f["name"] == "sType" and f["values"]), None)
        lay["stype"] = self.stype_values.get(stype) if stype else None
        lay["stype_name"] = stype
        self.layouts[name] = lay
        return lay


def required(reg):
    """Command and type names of Vulkan 1.0-1.4 and the selected extensions."""
    commands, types, struct_types = set(), set(), set()
    def collect(parent, into_commands):
        for req in parent.findall("require"):
            if not vulkan_api(req):
                continue
            if into_commands:
                for c in req.findall("command"):
                    commands.add(c.get("name"))
            for t in req.findall("type"):
                (types if into_commands else struct_types).add(t.get("name"))
    for f in reg.root.findall("feature"):
        if "vulkan" in f.get("api", "vulkan").split(",") and VERSION.match(f.get("name")):
            collect(f, True)
    for x in reg.root.find("extensions").findall("extension"):
        name = x.get("name")
        supported = x.get("supported", "").split(",")
        if "vulkan" not in supported:
            continue
        if name in EXTENSIONS:
            collect(x, True)
        elif name in STRUCT_ONLY:
            collect(x, False)
    return commands, types, struct_types


class Generator:
    def __init__(self, reg):
        self.reg = reg
        self.structs = {}  # name -> index
        self.order = []
        self.lines = []

    # Whether a struct needs copying: it contains pointers, directly or inline.
    def needs(self, name, seen=None):
        lay = self.reg.layout(name)
        if lay is None:
            return False
        for f in lay["fields"]:
            if f["kind"] == "pointer" or f["kind"] == "pfn":
                return True
            if f["kind"] in ("struct",) and self.needs(f["type"]):
                return True
        return False

    def add_struct(self, name):
        name = self.reg.resolve(name)
        if name in self.structs:
            return self.structs[name]
        lay = self.reg.layout(name)
        if lay is None:
            return None
        self.structs[name] = len(self.order)
        self.order.append(name)
        for f in lay["fields"]:
            if f["kind"] in ("struct", "union"):
                self.add_struct(f["type"])
            elif f["kind"] == "pointer":
                t = self.reg.resolve(f["type"])
                if t in self.reg.types and self.reg.types[t].get("category") in ("struct", "union"):
                    self.add_struct(t)
        return self.structs[name]

    def pointer_offsets(self, name, base=0):
        lay = self.reg.layout(name)
        out = []
        for f in lay["fields"]:
            if lay["union"]:
                continue  # unions keep their bytes (device or host addresses)
            if f["kind"] in ("pointer", "pfn"):
                for i in range(f["count"]):
                    out.append(base + f["offset"] + 8 * i)
            elif f["kind"] == "struct" and self.needs(f["type"]):
                sub = self.reg.layout(f["type"])
                for i in range(f["count"]):
                    out += self.pointer_offsets(f["type"], base + f["offset"] + i * sub["size"])
        return out

    # C++ expression for a registry length in terms of struct field reads.
    def length(self, expr, lay, base="s"):
        if expr is None:
            return "1"
        expr = expr.split(",")[0].strip()
        if expr == "null-terminated":
            return None
        fields = {f["name"]: f for f in lay["fields"]}
        def field(match):
            n = match.group(0)
            if n in fields:
                f = fields[n]
                ctype = CTYPE.get(f["kind"], "std::uint64_t")
                if f["kind"] in ("i32",):
                    ctype = "std::uint32_t"
                return f"std::uint64_t(rd<{ctype}>({base}+{f['offset']}))"
            if n in self.reg.constants:
                return str(self.reg.constants[n])
            raise KeyError(n)
        if expr.startswith("latexmath"):
            raise KeyError(expr)
        return re.sub(r"[A-Za-z_][A-Za-z0-9_]*", field, expr)

    def fixer(self, name):
        lay = self.reg.layout(name)
        idx = self.structs[name]
        body = []
        if lay["union"]:
            return None
        for f in lay["fields"]:
            off = f["offset"]
            k = f["kind"]
            t = self.reg.resolve(f["type"])
            if k == "pfn":
                cb = CALLBACKS.get((name, f["name"]))
                if cb:
                    ud = next(g["offset"] for g in lay["fields"] if g["name"] == "pUserData")
                    body.append(f"x.callback(s+{off},s+{ud},{cb});")
                else:
                    body.append(f"x.function(s+{off},\"{name}.{f['name']}\");")
                continue
            if k == "struct" and self.needs(t):
                sub = self.structs[t]
                size = self.reg.layout(t)["size"]
                for i in range(f["count"]):
                    body.append(f"fix(x,{sub},s+{off + i * size},out);")
                continue
            if k != "pointer":
                continue
            if f["count"] != 1:
                body.append(f"x.unsupported(s+{off},\"{name}.{f['name']}\");")
                continue
            if f["name"] == "pNext":
                body.append(f"x.next(s+{off},{'false' if f['const'] else 'true'});")
                continue
            output = "false" if f["const"] else "true"
            try:
                n = self.length(f["len"], lay)
            except KeyError:
                body.append(f"x.unsupported(s+{off},\"{name}.{f['name']}\");")
                continue
            tcat = self.reg.types.get(t)
            tcat = tcat.get("category") if tcat is not None else None
            if f["ptrs"] == 2:
                if t == "char" and f["len"] and "null-terminated" in f["len"]:
                    body.append(f"x.strings(s+{off},{n});")
                else:
                    body.append(f"x.unsupported(s+{off},\"{name}.{f['name']}\");")
                continue
            if t == "char" and n is None:
                body.append(f"x.string(s+{off});")
                continue
            if t == "void":
                if f["name"] in OPAQUE_POINTERS:
                    continue
                if f["len"] is None:
                    body.append(f"x.raw(s+{off});")
                else:
                    body.append(f"x.data(s+{off},{n},{output});")
                continue
            if tcat in ("struct", "union"):
                sub = self.add_struct(t)
                if sub is None:
                    body.append(f"x.unsupported(s+{off},\"{name}.{f['name']}\");")
                    continue
                size = self.reg.layout(t)["size"]
                if self.needs(t) and tcat == "struct":
                    body.append(f"x.structs(s+{off},{sub},{n},{output});")
                else:
                    body.append(f"x.data(s+{off},({n})*{size},{output});")
                continue
            sc = self.reg.scalar(t)
            if sc is None or sc[1] == 0:
                body.append(f"x.unsupported(s+{off},\"{name}.{f['name']}\");")
                continue
            body.append(f"x.data(s+{off},({n})*{sc[1]},{output});")
        only_next = all(b.startswith("x.next(") for b in body)
        if not body or (only_next and lay["stype"] is not None and lay["fields"][1]["name"] == "pNext"):
            return None
        return body

    def command(self, cname, real):
        c = self.reg.commands[real]
        proto = c.find("proto")
        ret = proto.find("type").text
        params = []
        for p in c.findall("param"):
            if not vulkan_api(p):
                continue
            src = "".join(p.itertext())
            pname = p.find("name").text
            before, after = src.split(pname, 1)
            dims = re.findall(r"\[([^\]]+)\]", after)
            params.append(dict(type=p.find("type").text, name=pname, ptrs=before.count("*") + len(dims),
                               const=before.strip().startswith("const"), len=p.get("altlen") or p.get("len"),
                               dims=[int(d) if d.isdigit() else self.reg.constants[d] for d in dims]))
        names = {p["name"]: i for i, p in enumerate(params)}
        args, protos = [], []
        for i, p in enumerate(params):
            t = self.reg.resolve(p["type"])
            if p["ptrs"] == 0:
                sc = self.reg.scalar(t)
                if sc is None:
                    return None
                k = sc[0]
                if k == "dispatch":
                    protos.append("void*"); args.append(f"x.handle({i})")
                elif k == "handle":
                    protos.append("std::uint64_t"); args.append(f"x.arg({i})")
                elif k in ("f32", "f64"):
                    protos.append(CTYPE[k]); args.append(f"x.fp<{CTYPE[k]}>({i})")
                elif k in CTYPE:
                    protos.append(CTYPE[k]); args.append(f"{CTYPE[k]}(x.arg({i}))")
                elif k == "ptr":
                    protos.append("std::uint64_t"); args.append(f"x.arg({i})")
                elif k == "pfn":
                    return None
                else:
                    return None
                continue
            # Pointer parameter.
            protos.append("const void*" if p["const"] else "void*")
            if p["dims"]:
                sc = self.reg.scalar(t)
                n = p["dims"][0]
                args.append(f"x.in_data({i},{n * sc[1]})" if p["const"] else f"x.out_data({i},{n * sc[1]})")
                continue
            # Length in terms of other parameters.
            count = "1"
            if p["len"]:
                expr = p["len"].split(",")[0]
                if expr == "null-terminated":
                    count = None
                else:
                    member = re.fullmatch(r"(\w+)->(\w+)", expr)
                    if member:
                        q = params[names[member.group(1)]]
                        lay = self.reg.layout(self.reg.resolve(q["type"]))
                        f = next(f for f in lay["fields"] if f["name"] == member.group(2))
                        expr = f"x.member({names[member.group(1)]},{f['offset']},{f['size']})"
                    def repl(m):
                        n = m.group(0)
                        if n.startswith("x.member") or n in ("x", "member"):
                            return n
                        if n not in names:
                            raise KeyError(n)
                        q = params[names[n]]
                        if q["ptrs"]:
                            sc = self.reg.scalar(self.reg.resolve(q["type"]))
                            return f"x.count({names[n]},{sc[1]})"
                        # Stack slots of 32-bit arguments carry undefined upper bits.
                        sc = self.reg.scalar(self.reg.resolve(q["type"]))
                        if sc and sc[0] in CTYPE and sc[0] not in ("f32", "f64"):
                            return f"std::uint64_t({CTYPE[sc[0]]}(x.arg({names[n]})))"
                        return f"std::uint64_t(x.arg({names[n]}))"
                    try:
                        count = re.sub(r"[A-Za-z_][A-Za-z0-9_]*", repl, expr)
                    except KeyError:
                        return None
            if t == "VkAllocationCallbacks":
                args.append(f"x.allocator({i})")
                continue
            if t == "char":
                if count is None:
                    args.append(f"x.in_string({i})")
                    continue
                return None
            if p["ptrs"] == 2:
                if t == "void":
                    args.append(f"x.out_data({i},8)")  # ppData: handwritten where it matters
                    continue
                return None
            tcat = self.reg.types.get(t)
            tcat = tcat.get("category") if tcat is not None else None
            if t == "void":
                if not p["len"]:
                    # Untyped data the implementation reads in place:
                    # descriptor template payloads and host pointers.
                    args.append(f"x.raw_arg({i})")
                    continue
                if count is None:
                    return None
                args.append(f"x.in_data({i},{count})" if p["const"] else f"x.out_data({i},{count})")
                continue
            if tcat in ("struct", "union"):
                sub = self.add_struct(t)
                if sub is None:
                    return None
                size = self.reg.layout(t)["size"]
                if self.needs(t) and tcat == "struct":
                    args.append(f"x.in_structs({i},{sub},{count})" if p["const"]
                                else f"x.out_structs({i},{sub},{count})")
                else:
                    args.append(f"x.in_data({i},({count})*{size})" if p["const"]
                                else f"x.out_data({i},({count})*{size})")
                continue
            sc = self.reg.scalar(t)
            if sc is None or sc[1] == 0:
                return None
            args.append(f"x.in_data({i},({count})*{sc[1]})" if p["const"] else f"x.out_data({i},({count})*{sc[1]})")
        rt = self.reg.resolve(ret)
        if rt == "void":
            rproto, call, result = "void", "fn({});", "0"
        elif rt == "PFN_vkVoidFunction":
            return None  # vkGet*ProcAddr are handwritten
        else:
            sc = self.reg.scalar(rt)
            if sc is None or sc[0] not in CTYPE:
                return None
            rproto = CTYPE[sc[0]]
            call, result = "const auto r = fn({});", f"Va(std::make_unsigned_t<{rproto}>(r))"
        first = self.reg.resolve(params[0]["type"]) if params else ""
        scope = ("Scope::Global" if first not in ("VkInstance", "VkPhysicalDevice", "VkDevice", "VkQueue", "VkCommandBuffer")
                 else "Scope::Instance" if first in ("VkInstance", "VkPhysicalDevice") else "Scope::Device")
        if cname in ("vkGetInstanceProcAddr", "vkEnumerateInstanceVersion", "vkEnumerateInstanceExtensionProperties",
                     "vkEnumerateInstanceLayerProperties", "vkCreateInstance"):
            scope = "Scope::Global"
        sig = f"{rproto}(*)({','.join(protos)})"
        body = [f"auto fn = reinterpret_cast<{sig}>(x.fn);",
                call.format(",".join(args)), "x.finish();", f"return {result};"]
        return scope, body

    def emit(self, out):
        commands, _types, struct_types = required(self.reg)
        exported = set()
        for c in self.reg.root.find("commands").findall("command"):
            if c.get("export") and "vulkan" in c.get("export").split(","):
                name = c.get("name") or c.find("proto").find("name").text
                exported.add(name)
        # The Windows loader also exports the window-system integration
        # commands, so programs can import vkCreateWin32SurfaceKHR and the
        # swapchain functions statically.
        loader_extensions = {"VK_KHR_surface", "VK_KHR_swapchain", "VK_KHR_display",
                             "VK_KHR_display_swapchain", "VK_KHR_win32_surface"}
        for ext in self.reg.root.find("extensions").findall("extension"):
            if ext.get("name") in loader_extensions:
                for req in ext.findall("require"):
                    for cmd in req.findall("command"):
                        exported.add(cmd.get("name"))
        thunks = []
        skipped = []
        for cname in sorted(commands):
            real = cname
            seen = 0
            while real in self.reg.command_aliases and seen < 8:
                real, seen = self.reg.command_aliases[real], seen + 1
            if real not in self.reg.commands:
                continue
            res = self.command(cname, real)
            if res is None:
                skipped.append(cname)
                thunks.append((cname, None, None))
                continue
            thunks.append((cname, res[0], res[1]))
        # Every structure of the selected features and of the probed extensions.
        for f in self.reg.root.findall("feature"):
            if VERSION.match(f.get("name", "")) and "vulkan" in f.get("api", "vulkan").split(","):
                for req in f.findall("require"):
                    for t in req.findall("type"):
                        n = self.reg.resolve(t.get("name"))
                        if n in self.reg.types and self.reg.types[n].get("category") == "struct":
                            self.add_struct(n)
        for x in self.reg.root.find("extensions").findall("extension"):
            if x.get("name") in EXTENSIONS or x.get("name") in STRUCT_ONLY:
                if "vulkan" not in x.get("supported", "").split(","):
                    continue
                for req in x.findall("require"):
                    if not vulkan_api(req):
                        continue
                    for t in req.findall("type"):
                        n = self.reg.resolve(t.get("name"))
                        if n in self.reg.types and self.reg.types[n].get("category") == "struct":
                            self.add_struct(n)
        fixers = {}
        i = 0
        while i < len(self.order):  # fixers may add more structures
            fixers[self.order[i]] = self.fixer(self.order[i])
            i += 1
        w = out.append
        w("// Generated by tools/vulkan/gen_vulkan.py from the Vulkan registry. Do not edit.")
        w(f"// {len(self.order)} structures, {len(thunks)} commands ({len(skipped)} handwritten or unsupported).")
        w("")
        w("#ifdef VULKAN_STRUCT_FIXERS")
        for name in self.order:
            body = fixers[name]
            if body is None:
                continue
            w(f"void fix_{name}(Ctx& x, std::byte* s, bool out) {{")
            w("    (void)out;")
            for b in body:
                w("    " + b)
            w("}")
        w("#endif")
        w("")
        w("#ifdef VULKAN_STRUCT_TABLE")
        offsets = []
        rows = []
        for name in self.order:
            lay = self.reg.layout(name)
            ptrs = self.pointer_offsets(name)
            start = len(offsets)
            offsets += ptrs
            fix = f"fix_{name}" if fixers[name] is not None else "nullptr"
            stype = lay["stype"] if lay["stype"] is not None else 0
            chained = "true" if lay["stype"] is not None and len(lay["fields"]) > 1 and lay["fields"][1]["name"] == "pNext" else "false"
            needs = "true" if self.needs(name) else "false"
            rows.append(f"    {{\"{name}\",{lay['size']},{stype}u,{fix},{start},{len(ptrs)},{chained},{needs}}},")
        w("const std::uint16_t pointer_offsets[] = {")
        for i in range(0, len(offsets), 16):
            w("    " + ",".join(str(o) for o in offsets[i:i + 16]) + ",")
        w("};")
        w("const StructInfo struct_table[] = {")
        out.extend(rows)
        w("};")
        stypes = sorted({(self.reg.layout(n)["stype"], self.structs[n]) for n in self.order
                         if self.reg.layout(n)["stype"] is not None}, key=lambda p: p[0])
        dedup = {}
        for v, i in stypes:
            dedup.setdefault(v, i)
        w("const std::pair<std::uint32_t,std::uint16_t> stype_table[] = {")
        for v, i in sorted(dedup.items()):
            w(f"    {{{v}u,{i}}}, // {self.order[i]}")
        w("};")
        w("#endif")
        w("")
        w("#ifdef VULKAN_COMMANDS")
        for cname, scope, body in thunks:
            if body is None:
                continue
            w(f"Va cmd_{cname}(Ctx& x) {{")
            for b in body:
                w("    " + b)
            w("}")
        w("const CommandInfo command_table[] = {")
        for cname, scope, body in thunks:
            fn = f"cmd_{cname}" if body is not None else "nullptr"
            sc = scope or "Scope::Unknown"
            if body is None:
                # Handwritten thunks set the scope themselves.
                real = cname
                while real in self.reg.command_aliases:
                    real = self.reg.command_aliases[real]
                c = self.reg.commands[real]
                ps = [p for p in c.findall("param") if vulkan_api(p)]
                first = self.reg.resolve(ps[0].find("type").text) if ps else ""
                sc = ("Scope::Instance" if first in ("VkInstance", "VkPhysicalDevice") else
                      "Scope::Device" if first in ("VkDevice", "VkQueue", "VkCommandBuffer") else "Scope::Global")
                if cname in ("vkGetInstanceProcAddr", "vkCreateInstance"):
                    sc = "Scope::Global"
            exp = "true" if cname in exported else "false"
            w(f"    {{\"{cname}\",{fn},{sc},{exp}}},")
        w("};")
        w("#endif")
        return skipped

    def layout_check(self, out):
        w = out.append
        w("// Generated layout check: compile against vulkan_core.h.")
        w("#include <stddef.h>")
        w("#define VK_ENABLE_BETA_EXTENSIONS 1")
        w("#include <vulkan/vulkan_core.h>")
        w("#include <vulkan/vulkan_beta.h>")
        for name in self.order:
            lay = self.reg.layout(name)
            if any(f["kind"] in ("ptr",) and f["type"] in PLATFORM for f in lay["fields"]):
                continue
            if "Win32" in name or "FullScreenExclusive" in name or name == "VkMetalSurfaceCreateInfoEXT":
                continue  # declared in the platform headers
            w(f"_Static_assert(sizeof({name}) == {lay['size']}, \"{name} size\");")
            if lay["union"]:
                continue
            for f in lay["fields"]:
                if f["bits"] is not None:
                    continue
                w(f"_Static_assert(offsetof({name}, {f['name']}) == {f['offset']}, \"{name}.{f['name']}\");")


def main():
    reg = Registry(sys.argv[1])
    gen = Generator(reg)
    out = []
    if sys.argv[2] == "--layout-check":
        gen.emit([])
        gen.layout_check(out)
        target = sys.argv[3]
    else:
        skipped = gen.emit(out)
        target = sys.argv[2]
        sys.stderr.write(f"{len(gen.order)} structures; handwritten or unsupported commands: {' '.join(skipped)}\n")
    with open(target, "w") as f:
        f.write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
