// Draws and dispatches of pipelines the AIR translator compiled (owner: A5;
// commands.hpp, foreign_pipeline.hpp).
//
// The translator decides the binding: per draw or dispatch, what the encoder
// has bound becomes a BindState (its Metal-shaped description), the
// pipeline's plan for that state's shape (memoized) says what each layout
// binding takes, and the plan's commands for this call give the buffer
// ranges, push constants, specialization and the Vulkan draw or dispatch.
// Covered: buffers, setBytes data, textures (through the views the plan
// names), samplers, constant blobs, vertex buffers, direct and indexed draws,
// and direct dispatches. Anything else the plan asks for (argument tables,
// heaps, neutral stand-ins, indirect forms, ...) fails explicitly, naming it.
#include "alchemy/darwin/metal/commands.hpp"

#include "alchemy/darwin/metal/air_translator.hpp"
#include "alchemy/darwin/metal/foreign_pipeline.hpp"
#include "alchemy/perf.hpp"

#include <cstring>
#include <stdexcept>

namespace alchemy::metal {

namespace {

constexpr std::uint32_t texture_types = 10;

std::uint32_t u32(const json::Value& value, const char* what) {
    const auto v = value.as_u64();
    if (!v || *v > 0xffffffffULL) throw std::runtime_error(std::string("translated binding: ") + what + " is not a 32-bit number");
    return static_cast<std::uint32_t>(*v);
}

// The serialized form of an enumeration member (air::metal_enum) by name.
json::Value name(const char* type, std::uint32_t raw) { return air::metal_enum(type, raw); }

json::Value sampler_descriptor(const SamplerDescriptor& d) {
    auto out = air::template_of("SamplerDescriptor");
    out.set("min_filter", name("SamplerMinMagFilter", d.min_filter));
    out.set("mag_filter", name("SamplerMinMagFilter", d.mag_filter));
    out.set("mip_filter", name("SamplerMipFilter", d.mip_filter));
    out.set("s_address_mode", name("SamplerAddressMode", d.address[0]));
    out.set("t_address_mode", name("SamplerAddressMode", d.address[1]));
    out.set("r_address_mode", name("SamplerAddressMode", d.address[2]));
    out.set("border_color", name("SamplerBorderColor", d.border_color));
    out.set("compare_function", name("CompareFunction", d.compare_function));
    out.set("max_anisotropy", d.max_anisotropy);
    out.set("lod_min_clamp", static_cast<double>(d.lod_min));
    out.set("lod_max_clamp", static_cast<double>(d.lod_max));
    out.set("normalized_coordinates", d.normalized_coordinates);
    out.set("lod_average", d.lod_average);
    return out;
}

json::Value texture_facts(const Texture& t) {
    const auto& d = t.descriptor;
    if (static_cast<std::uint32_t>(d.type) >= texture_types || t.is_buffer())
        throw std::runtime_error("Alchemy Metal: texture buffers bound to translated pipelines are not implemented");
    auto facts = air::template_of("TextureFacts");
    facts.set("texture_type", name("TextureType", static_cast<std::uint32_t>(d.type)));
    facts.set("pixel_format", name("PixelFormat", d.pixel_format));
    facts.set("sample_count", d.sample_count);
    facts.set("usage", static_cast<std::uint64_t>(d.usage));
    facts.set("array_length", d.array_length);
    facts.set("mipmap_level_count", d.mipmap_levels);
    auto swizzle = json::Value::object();
    const char* channels[] = {"red", "green", "blue", "alpha"};
    for (int i = 0; i < 4; ++i) swizzle.set(channels[i], name("TextureSwizzle", d.swizzle[i]));
    facts.set("swizzle", std::move(swizzle));
    return facts;
}

// A plan's slot reference: its stage table and index.
struct Slot {
    std::string stage;
    std::uint32_t index{};
};
Slot slot_of(const json::Value& slot) {
    const auto* stage = slot["stage"].as_string();
    if (!stage) throw std::runtime_error("translated binding: a slot without a stage: " + slot.dump());
    return {*stage, u32(slot["index"], "slot index")};
}

VkShaderStageFlagBits stage_bit(const std::string& stage) {
    if (stage == "Vertex") return VK_SHADER_STAGE_VERTEX_BIT;
    if (stage == "Fragment") return VK_SHADER_STAGE_FRAGMENT_BIT;
    if (stage == "Kernel") return VK_SHADER_STAGE_COMPUTE_BIT;
    throw std::runtime_error("translated binding: stage " + stage + " is not implemented");
}

// Samplers made for plans' sampler writes, per device, by their serialized
// vk::SamplerDesc (few: one per distinct sampler state and use).
struct ForeignSamplers {
    Device* device{};
    std::mutex mutex;
    std::map<std::string, VkSampler> samplers;
    VkSampler get(const json::Value& desc) {
        std::lock_guard lock(mutex);
        auto& slot = samplers[desc.dump()];
        if (!slot) {
            VkSamplerReductionModeCreateInfo reduction{};
            const auto info = air::sampler_create_info(desc, reduction);
            check(device->vk.vkCreateSampler(device->device, &info, nullptr, &slot), "vkCreateSampler");
        }
        return slot;
    }
    void cleanup() {
        for (auto& [key, sampler] : samplers) device->vk.vkDestroySampler(device->device, sampler, nullptr);
        samplers.clear();
    }
};

ForeignSamplers& foreign_samplers(Device& device) {
    return device.extension<ForeignSamplers>("air-samplers", [&device] {
        auto made = std::make_shared<ForeignSamplers>();
        made->device = &device;
        return made;
    });
}

// Neutral sink buffer (64 KiB) and ExecutionStatus buffer (256 B) for translated
// pipelines that read resident root tables or track resident-set misses.
struct ForeignRuntimeBuffers {
    static constexpr VkDeviceSize sink_size = 65536;
    static constexpr VkDeviceSize status_offset = sink_size;
    static constexpr VkDeviceSize total_size = sink_size + 256;
    Device* device{};
    VkBuffer buffer{};
    Allocation memory;
    VkDeviceAddress sink_address{};
    VkDeviceAddress status_address{};
    void cleanup() {
        if (buffer) {
            device->vk.vkDestroyBuffer(device->device, buffer, nullptr);
            buffer = VK_NULL_HANDLE;
        }
        if (memory.memory) device->free(memory);
    }
};

ForeignRuntimeBuffers& foreign_runtime_buffers(Device& device) {
    return device.extension<ForeignRuntimeBuffers>("air-runtime-buffers", [&device] {
        auto made = std::make_shared<ForeignRuntimeBuffers>();
        made->device = &device;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = ForeignRuntimeBuffers::total_size;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(device.vk.vkCreateBuffer(device.device, &info, nullptr, &made->buffer), "vkCreateBuffer");
        VkMemoryRequirements req{};
        device.vk.vkGetBufferMemoryRequirements(device.device, made->buffer, &req);
        made->memory = device.allocate(req, MemoryKind::host_visible, false);
        check(device.vk.vkBindBufferMemory(device.device, made->buffer, made->memory.memory, made->memory.offset), "vkBindBufferMemory");
        if (made->memory.mapped) std::memset(made->memory.mapped, 0, ForeignRuntimeBuffers::total_size);
        VkBufferDeviceAddressInfo addr{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        addr.buffer = made->buffer;
        made->sink_address = device.vk.vkGetBufferDeviceAddress(device.device, &addr);
        made->status_address = made->sink_address + ForeignRuntimeBuffers::status_offset;
        return made;
    });
}

void write_u64_le(std::uint8_t* dst, std::uint64_t value) {
    std::memcpy(dst, &value, sizeof(value));
}

void unsupported_if(const json::Value& value, const char* what) {
    const bool present = !(value.is_null() || (value.is_array() && value.size() == 0) ||
                           (value.as_bool() && !*value.as_bool()));
    if (present) throw std::runtime_error(std::string("Alchemy Metal: a translated pipeline's ") + what + " is not implemented");
}

} // namespace

void CommandBuffer::set_render_pipeline(std::shared_ptr<air::ForeignPipeline> pipeline) {
    require(EncoderKind::render, "setRenderPipelineState:");
    perf::add(perf::mtl_set_pipeline);
    retain(pipeline);
    foreign_render_ = std::move(pipeline);
    render_pipeline_.reset();
    mesh_pipeline_.reset();
}

void CommandBuffer::set_compute_pipeline(std::shared_ptr<air::ForeignPipeline> pipeline) {
    require(EncoderKind::compute, "setComputePipelineState:");
    perf::add(perf::mtl_set_pipeline);
    retain(pipeline);
    foreign_compute_ = std::move(pipeline);
    compute_pipeline_.reset();
}

json::Value CommandBuffer::foreign_state(bool render) {
    auto state = air::template_of("BindState");
    auto stages = json::Value::object();
    const auto table = [&](StageState& st, const char* stage, bool kernel) {
        auto t = air::template_of("StageTable");
        auto& buffers = *t.find("buffers");
        for (std::uint32_t i = 0; i < st.buffers.size(); ++i) {
            const auto& b = st.buffers[i];
            auto bound = json::Value::object(), wrapped = json::Value::object();
            if (b.buffer) {
                bound.set("length", static_cast<std::uint64_t>(b.buffer->length));
                bound.set("offset", b.offset);
                bound.set("gpu_address", static_cast<std::uint64_t>(b.buffer->address));
                bound.set("device_address", static_cast<std::uint64_t>(b.buffer->address));
                if (b.attribute_stride == ~std::uint64_t{0}) bound.set("attribute_stride", nullptr);
                else bound.set("attribute_stride", b.attribute_stride);
                wrapped.set("Buffer", std::move(bound));
            } else if (b.vk_buffer) {
                bound.set("len", b.bytes_length);
                if (b.attribute_stride == ~std::uint64_t{0}) bound.set("attribute_stride", nullptr);
                else bound.set("attribute_stride", b.attribute_stride);
                wrapped.set("Bytes", std::move(bound));
            } else {
                continue;
            }
            buffers.set(std::to_string(i), std::move(wrapped));
        }
        auto& textures = *t.find("textures");
        for (std::uint32_t i = 0; i < st.textures.size(); ++i) {
            if (!st.textures[i]) continue;
            auto bound = json::Value::object(), wrapped = json::Value::object();
            bound.set("facts", texture_facts(*st.textures[i]));
            bound.set("resource_id", nullptr);
            wrapped.set("Texture", std::move(bound));
            textures.set(std::to_string(i), std::move(wrapped));
        }
        auto& samplers = *t.find("samplers");
        for (std::uint32_t i = 0; i < st.samplers.size(); ++i) {
            if (!st.samplers[i]) continue;
            auto bound = json::Value::object();
            bound.set("desc", sampler_descriptor(st.samplers[i]->descriptor));
            bound.set("resource_id", nullptr);
            samplers.set(std::to_string(i), std::move(bound));
        }
        if (kernel) {
            auto& lengths = *t.find("threadgroup_lengths");
            for (std::uint32_t i = 0; i < threadgroup_memory_.size(); ++i)
                if (threadgroup_memory_[i]) lengths.set(std::to_string(i), threadgroup_memory_[i]);
        }
        stages.set(stage, std::move(t));
    };
    if (render) {
        table(render_stages_[0], "Vertex", false);
        table(render_stages_[1], "Fragment", false);
        auto area = json::Value::array();
        area.push(extent_.width);
        area.push(extent_.height);
        state.set("render_area", std::move(area));
        state.set("viewport_count", viewport_count_);
        state.set("render_target_array_length", pass_layers_);
    } else {
        table(compute_stage_, "Kernel", true);
    }
    state.set("stages", std::move(stages));
    if (!used_resources_.empty()) {
        auto used = json::Value::array();
        std::uint32_t token = 0;
        for (const auto& u : used_resources_) {
            auto entry = json::Value::object();
            if (u.buffer) {
                if (!u.buffer->address) continue;
                entry.set("class", "Buffer");
                entry.set("gpu_address", static_cast<std::uint64_t>(u.buffer->address));
                entry.set("length", static_cast<std::uint64_t>(u.buffer->length));
                entry.set("device_address", static_cast<std::uint64_t>(u.buffer->address));
                entry.set("resource_id", nullptr);
            } else if (u.heap) {
                continue;
            } else if (u.texture) {
                auto cls = json::Value::object();
                cls.set("Texture", texture_facts(*u.texture));
                entry.set("class", std::move(cls));
                entry.set("gpu_address", nullptr);
                entry.set("length", static_cast<std::uint64_t>(0));
                entry.set("device_address", nullptr);
                entry.set("resource_id", nullptr);
            } else {
                continue;
            }
            entry.set("usage", u.usage);
            entry.set("stages", render ? u.stages : std::uint64_t{0});
            entry.set("token", token++);
            used.push(std::move(entry));
        }
        state.set("used_resources", std::move(used));
    }
    return state;
}

VkImageView CommandBuffer::foreign_view(const std::shared_ptr<Texture>& texture, const json::Value& view) {
    const auto key = std::to_string(reinterpret_cast<std::uintptr_t>(texture->image)) + ':' + std::to_string(texture->base_level) + ':' +
                     std::to_string(texture->base_layer) + ':' + view.dump();
    if (const auto found = foreign_view_cache_.find(key); found != foreign_view_cache_.end()) return found->second;
    const auto& d = texture->descriptor;
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.image = texture->image;
    info.viewType = static_cast<VkImageViewType>(u32(view["view_type"], "view type"));
    info.format = static_cast<VkFormat>(u32(view["format"], "view format"));
    const auto& c = view["components"];
    info.components = {static_cast<VkComponentSwizzle>(c["r"].as_u64().value_or(0)), static_cast<VkComponentSwizzle>(c["g"].as_u64().value_or(0)),
                       static_cast<VkComponentSwizzle>(c["b"].as_u64().value_or(0)), static_cast<VkComponentSwizzle>(c["a"].as_u64().value_or(0))};
    info.subresourceRange.aspectMask = u32(view["aspect"], "view aspect");
    if (const auto level = view["level"].as_u64()) {
        info.subresourceRange.baseMipLevel = texture->base_level + static_cast<std::uint32_t>(*level);
        info.subresourceRange.levelCount = 1;
    } else {
        info.subresourceRange.baseMipLevel = texture->base_level;
        info.subresourceRange.levelCount = d.mipmap_levels;
    }
    const bool cube = d.type == TextureType::cube || d.type == TextureType::cube_array;
    info.subresourceRange.baseArrayLayer = texture->base_layer;
    info.subresourceRange.layerCount = d.type == TextureType::type3d ? 1 : d.array_length * (cube ? 6 : 1);
    // Only the usage this view is for: an image's other usages may not
    // suit the view's format (storage of an sRGB view).
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usage.usage = u32(view["layout"], "view layout") == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
    info.pNext = &usage;
    VkImageView created{};
    check(device->vk.vkCreateImageView(device->device, &info, nullptr, &created), "vkCreateImageView");
    foreign_views_.push_back(created);
    foreign_view_cache_.emplace(key, created);
    return created;
}

void CommandBuffer::foreign_bind(air::ForeignPipeline& pipeline, const json::Value& plan, const json::Value& state,
                                 const json::Value& ranges, const json::Value& descriptor_bytes, VkPipelineBindPoint point) {
    static_cast<void>(state);
    const bool render = point == VK_PIPELINE_BIND_POINT_GRAPHICS;
    const auto stage_table = [&](const std::string& stage) -> StageState& {
        if (stage == "Vertex" && render) return render_stages_[0];
        if (stage == "Fragment" && render) return render_stages_[1];
        if (stage == "Kernel" && !render) return compute_stage_;
        throw std::runtime_error("translated binding: stage " + stage + " in a " + (render ? "render" : "compute") + " encoder");
    };
    const auto texture_at = [&](const json::Value& slot_ref) -> const std::shared_ptr<Texture>& {
        const auto slot = slot_of(slot_ref);
        auto& st = stage_table(slot.stage);
        if (slot.index >= st.textures.size() || !st.textures[slot.index])
            throw std::runtime_error("translated binding: no texture at " + slot.stage + " texture " + std::to_string(slot.index));
        const auto& texture = st.textures[slot.index];
        if (render) prepare_in_pass(texture, (texture->descriptor.usage & texture_usage::shader_write) != 0);
        else prepare_texture(texture, (texture->descriptor.usage & texture_usage::shader_write) != 0);
        return texture;
    };
    const auto range_of = [&](std::uint32_t set, std::uint32_t binding) -> std::pair<VkDeviceSize, VkDeviceSize> {
        for (const auto& r : ranges.items())
            if (u32(r["set"], "range set") == set && u32(r["binding"], "range binding") == binding)
                return {r["range"]["offset"].as_u64().value_or(0), r["range"]["range"].as_u64().value_or(VK_WHOLE_SIZE)};
        throw std::runtime_error("translated binding: no descriptor range for set " + std::to_string(set) + " binding " +
                                 std::to_string(binding));
    };
    auto& samplers = foreign_samplers(*device);
    const auto& translator = air::TranslatorDevice::of(*device);
    const auto sampler_for = [&](const json::Value& use, std::int64_t format) {
        const auto slot = slot_of(use["slot"]);
        auto& st = stage_table(slot.stage);
        if (slot.index >= st.samplers.size() || !st.samplers[slot.index])
            throw std::runtime_error("translated binding: no sampler at " + slot.stage + " sampler " + std::to_string(slot.index));
        auto desc = air::sampler_desc(translator, sampler_descriptor(st.samplers[slot.index]->descriptor), use, format);
        return samplers.get(desc);
    };

    const auto& set_layouts = pipeline.set_layouts();
    std::vector<VkDescriptorSet> sets;
    for (const auto layout : set_layouts) sets.push_back(allocate_set(layout));
    const auto& writes = plan["descriptors"];
    std::vector<VkDescriptorBufferInfo> buffer_infos;
    std::vector<VkDescriptorImageInfo> image_infos;
    buffer_infos.reserve(writes.size());
    image_infos.reserve(writes.size());
    std::vector<VkWriteDescriptorSet> updates;
    for (const auto& w : writes.items()) {
        VkWriteDescriptorSet update{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        const auto set = u32(w["set"], "write set");
        if (set >= sets.size()) throw std::runtime_error("translated binding: a write to set " + std::to_string(set));
        update.dstSet = sets[set];
        update.dstBinding = u32(w["binding"], "write binding");
        update.dstArrayElement = u32(w["array_element"], "array element");
        update.descriptorCount = 1;
        update.descriptorType = static_cast<VkDescriptorType>(u32(w["ty"], "descriptor type"));
        const auto& source = w["source"];
        const std::string kind = source.is_object() && source.size() ? source.names()[0] : source.as_string() ? *source.as_string() : "";
        const auto& body = source.is_object() && source.size() ? source.items()[0] : source;
        if (kind == "Buffer") {
            const auto slot = slot_of(body["slot"]);
            auto& b = stage_table(slot.stage).buffers.at(slot.index);
            if (!b.buffer) throw std::runtime_error("translated binding: no buffer at " + slot.stage + " buffer " + std::to_string(slot.index));
            const auto [offset, range] = range_of(set, update.dstBinding);
            buffer_infos.push_back({b.buffer->buffer, offset, range});
            update.pBufferInfo = &buffer_infos.back();
        } else if (kind == "InlineBytes") {
            const auto slot = slot_of(body["slot"]);
            auto& b = stage_table(slot.stage).buffers.at(slot.index);
            if (!b.vk_buffer || b.buffer) throw std::runtime_error("translated binding: no setBytes data at " + slot.stage + " buffer " + std::to_string(slot.index));
            const auto [offset, range] = range_of(set, update.dstBinding);
            buffer_infos.push_back({b.vk_buffer, b.vk_offset + offset, range});
            update.pBufferInfo = &buffer_infos.back();
        } else if (kind == "Texture") {
            const auto& texture = texture_at(body["slot"]);
            image_infos.push_back({VK_NULL_HANDLE, foreign_view(texture, body["view"]), VK_IMAGE_LAYOUT_GENERAL});
            update.pImageInfo = &image_infos.back();
        } else if (kind == "CombinedImageSampler") {
            const auto& image = body["image"];
            const auto* texture_source = image.find("Texture");
            if (!texture_source) throw std::runtime_error("translated binding: combined image source " + image.dump() + " is not implemented");
            const auto& texture = texture_at((*texture_source)["slot"]);
            VkDescriptorImageInfo info{VK_NULL_HANDLE, foreign_view(texture, (*texture_source)["view"]), VK_IMAGE_LAYOUT_GENERAL};
            const auto& sampler = body["sampler"];
            if (const auto* slot_use = sampler.find("Slot")) {
                info.sampler = sampler_for(*slot_use, static_cast<std::int64_t>(u32((*texture_source)["view"]["format"], "view format")));
            } else if (!(sampler.as_string() && *sampler.as_string() == "Immutable")) {
                throw std::runtime_error("translated binding: sampler source " + sampler.dump() + " is not implemented");
            }
            image_infos.push_back(info);
            update.pImageInfo = &image_infos.back();
        } else if (kind == "Sampler") {
            image_infos.push_back({sampler_for(body, -1), VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED});
            update.pImageInfo = &image_infos.back();
        } else if (kind == "ConstantBlob") {
            const auto* stage = body["stage"].as_string();
            const auto bit = stage_bit(stage ? *stage : "");
            std::span<const std::uint8_t> blob;
            const auto& stages = pipeline.pipeline->info()["stages"];
            for (std::size_t i = 0; i < stages.size(); ++i)
                if (u32(stages[i]["stage"], "stage") == static_cast<std::uint32_t>(bit)) blob = pipeline.pipeline->constant_blob(i);
            const auto size = (blob.size() + 15) & ~std::size_t{15};
            const auto memory = upload(std::max<std::size_t>(size, 16), 64);
            std::memset(memory.pointer, 0, std::max<std::size_t>(size, 16));
            if (!blob.empty()) std::memcpy(memory.pointer, blob.data(), blob.size());
            buffer_infos.push_back({memory.buffer, memory.offset, std::max<std::size_t>(size, 16)});
            update.pBufferInfo = &buffer_infos.back();
        } else if (kind == "ArgumentTable" || kind == "HandleTable") {
            const json::Value* found = nullptr;
            for (const auto& db : descriptor_bytes.items()) {
                if (u32(db["set"], "descriptor_bytes set") == set && u32(db["binding"], "descriptor_bytes binding") == update.dstBinding) {
                    found = &db["bytes"];
                    break;
                }
            }
            if (!found)
                throw std::runtime_error("translated binding: missing descriptor_bytes for set " + std::to_string(set) +
                                         " binding " + std::to_string(update.dstBinding));
            const auto raw_len = found->size();
            const auto alloc_len = std::max<std::size_t>((raw_len + 15) & ~std::size_t{15}, 16);
            const auto memory = upload(alloc_len, 64);
            std::memset(memory.pointer, 0, alloc_len);
            for (std::size_t bi = 0; bi < raw_len; ++bi)
                memory.pointer[bi] = static_cast<std::uint8_t>((*found)[bi].as_u64().value_or(0));
            const VkDeviceSize bind_len = (kind == "HandleTable" && raw_len > 0) ? raw_len : alloc_len;
            buffer_infos.push_back({memory.buffer, memory.offset, bind_len});
            update.pBufferInfo = &buffer_infos.back();
        } else if (kind == "Neutral") {
            const auto* neutral = body.as_string();
            if (neutral && (*neutral == "Sink" || *neutral == "Buffer")) {
                auto& rt = foreign_runtime_buffers(*device);
                buffer_infos.push_back({rt.buffer, 0, ForeignRuntimeBuffers::sink_size});
                update.pBufferInfo = &buffer_infos.back();
            } else {
                throw std::runtime_error("Alchemy Metal: a translated pipeline's Neutral(" + body.dump() + ") is not implemented");
            }
        } else {
            throw std::runtime_error("Alchemy Metal: a translated pipeline's binding source " + (kind.empty() ? source.dump() : kind) +
                                     " is not implemented");
        }
        updates.push_back(update);
    }
    if (!updates.empty())
        device->vk.vkUpdateDescriptorSets(device->device, static_cast<std::uint32_t>(updates.size()), updates.data(), 0, nullptr);
    if (!sets.empty())
        device->vk.vkCmdBindDescriptorSets(current_, point, pipeline.layout(), 0, static_cast<std::uint32_t>(sets.size()), sets.data(), 0, nullptr);
    perf::add(perf::mtl_vk_binds);
}

void CommandBuffer::foreign_push(air::ForeignPipeline& pipeline, const json::Value& writes) {
    for (const auto& w : writes.items()) {
        std::vector<std::uint8_t> bytes;
        for (const auto& b : w["bytes"].items()) bytes.push_back(static_cast<std::uint8_t>(b.as_u64().value_or(0)));
        if (bytes.empty()) continue;
        device->vk.vkCmdPushConstants(current_, pipeline.layout(), u32(w["stages"], "push stages"), u32(w["offset"], "push offset"),
                                      static_cast<std::uint32_t>(bytes.size()), bytes.data());
    }
}

void CommandBuffer::foreign_push_holes(air::ForeignPipeline& pipeline, const json::Value& holes, VkDeviceAddress root_table,
                                       VkDeviceAddress exec_status, VkDeviceAddress region_record) {
    for (const auto& h : holes.items()) {
        const auto push_addr = [&](const json::Value& field, VkDeviceAddress addr, const char* what) {
            if (!addr) throw std::runtime_error(std::string("translated push hole: missing ") + what);
            std::uint64_t val = static_cast<std::uint64_t>(addr);
            device->vk.vkCmdPushConstants(current_, pipeline.layout(), u32(field["stages"], "hole stages"),
                                          u32(field["offset"], "hole offset"), sizeof(val), &val);
        };
        if (const auto* f = h.find("RootTableAddress")) {
            push_addr(*f, root_table, "root table address");
        } else if (const auto* f = h.find("ExecutionStatusAddress")) {
            push_addr(*f, exec_status, "execution status address");
        } else if (const auto* f = h.find("ReplayRegionAddress")) {
            push_addr(*f, region_record, "region record address");
        } else {
            throw std::runtime_error("Alchemy Metal: a translated pipeline's push hole " + h.dump() + " is not implemented");
        }
    }
}

void CommandBuffer::restore_native_state() {
    native_state_lost_ = false;
    if (!viewports_.empty())
        device->vk.vkCmdSetViewportWithCount(current_, static_cast<std::uint32_t>(viewports_.size()), viewports_.data());
    emit_scissors();
    device->vk.vkCmdSetDepthBiasEnable(current_, depth_bias_enabled_ ? VK_TRUE : VK_FALSE);
    device->vk.vkCmdSetDepthBoundsTestEnable(current_, VK_FALSE);
}

void CommandBuffer::foreign_draw(std::uint32_t primitive, const json::Value& draw, const std::shared_ptr<Buffer>& index_buffer,
                                 const std::shared_ptr<Buffer>& indirect) {
    require(EncoderKind::render, "draw");
    auto& foreign = *foreign_render_;
    auto state = foreign_state(true);
    state.set("primitive_type", name("PrimitiveType", primitive));
    const auto planned = foreign.plan(state);
    const auto commands = planned.plan->draw(state, draw);
    unsupported_if(commands["amplifications"], "vertex amplification");
    unsupported_if(commands["index_bounds_pass"], "index bounds pass");
    unsupported_if(commands["mesh_dispatch"], "mesh dispatch");
    unsupported_if(commands["tessellation_dispatch"], "tessellation dispatch");
    auto& rt_bufs = foreign_runtime_buffers(*device);
    std::map<std::uint32_t, VkDeviceAddress> render_roots;
    for (const auto& pair : commands["root_tables"].items()) {
        const auto stage_flags = u32(pair[0], "root table stages");
        const auto& bytes = pair[1]["bytes"];
        const auto raw_len = bytes.size();
        const auto alloc_len = std::max<std::size_t>((raw_len + 31) & ~std::size_t{31}, 64);
        const auto mem = upload(alloc_len, 32);
        std::memset(mem.pointer, 0, alloc_len);
        for (std::size_t bi = 0; bi < raw_len; ++bi)
            mem.pointer[bi] = static_cast<std::uint8_t>(bytes[bi].as_u64().value_or(0));
        if (alloc_len >= 40) write_u64_le(mem.pointer + 32, rt_bufs.sink_address);
        render_roots[stage_flags] = mem.address;
    }
    // An indexed indirect draw whose index fetch nothing bounds needs its
    // arguments on the CPU, which a GPU-written buffer cannot give here.
    if (commands["indirect_needs_arguments"].as_bool().value_or(false))
        throw std::runtime_error("Alchemy Metal: a translated indexed indirect draw that needs its arguments on the CPU "
                                 "is not implemented");
    perf::add(perf::mtl_draws);
    auto& pipeline = *planned.pipeline;
    const auto topology = primitive_topology(primitive);
    const auto vk_pipeline = pipeline.render(commands["specialization"], topology, raster_variant_);
    const auto command = current_;
    device->vk.vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, vk_pipeline);
    bound_pipeline_ = vk_pipeline;
    bound_layout_ = pipeline.layout();
    bound_topology_ = UINT32_MAX;
    for (auto& stage : render_stages_) stage.dirty = true;
    native_state_lost_ = true;
    // The translated pipeline's viewport and scissor are dynamic (with or without count).
    const auto& graphics_info = pipeline.pipeline->info()["graphics"];
    const auto& dyn = graphics_info["dynamic_states"];
    const auto has_dyn = [&](VkDynamicState want) {
        for (const auto& ds : dyn.items())
            if (ds.as_u64() == static_cast<std::uint64_t>(want)) return true;
        return false;
    };
    const std::uint32_t fixed_vp = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(graphics_info["viewport_count"].as_u64().value_or(1)));
    if (has_dyn(VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT)) {
        if (!viewports_.empty())
            device->vk.vkCmdSetViewportWithCount(command, static_cast<std::uint32_t>(viewports_.size()), viewports_.data());
    } else if (!viewports_.empty()) {
        std::vector<VkViewport> vps(fixed_vp, viewports_.front());
        for (std::uint32_t i = 0; i < std::min<std::size_t>(viewports_.size(), vps.size()); ++i) vps[i] = viewports_[i];
        device->vk.vkCmdSetViewport(command, 0, fixed_vp, vps.data());
    }
    const std::uint32_t scissor_count = has_dyn(VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT)
                                            ? std::max<std::uint32_t>(1, static_cast<std::uint32_t>(viewports_.size()))
                                            : fixed_vp;
    std::vector<VkRect2D> sc(scissor_count, VkRect2D{{0, 0}, extent_});
    for (std::uint32_t i = 0; i < std::min<std::size_t>(scissors_.size(), sc.size()); ++i) sc[i] = scissors_[i];
    if (has_dyn(VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT))
        device->vk.vkCmdSetScissorWithCount(command, scissor_count, sc.data());
    else
        device->vk.vkCmdSetScissor(command, 0, scissor_count, sc.data());
    device->vk.vkCmdSetPrimitiveTopology(command, topology);
    device->vk.vkCmdSetPrimitiveRestartEnable(command, primitive == 2 || primitive == 4 ? VK_TRUE : VK_FALSE);
    foreign_bind(pipeline, planned.plan->info(), state, commands["descriptor_ranges"], commands["descriptor_bytes"],
                 VK_PIPELINE_BIND_POINT_GRAPHICS);
    foreign_push(pipeline, commands["push_constants"]);
    for (const auto& h : commands["push_holes"].items()) {
        if (const auto* f = h.find("RootTableAddress")) {
            const auto st = u32((*f)["stages"], "hole stages");
            const auto it = render_roots.find(st);
            const auto addr = it != render_roots.end() ? it->second : (!render_roots.empty() ? render_roots.begin()->second : 0);
            foreign_push_holes(pipeline, [&] { auto a = json::Value::array(); a.push(h); return a; }(), addr, rt_bufs.status_address, 0);
        } else {
            foreign_push_holes(pipeline, [&] { auto a = json::Value::array(); a.push(h); return a; }(), 0, rt_bufs.status_address, 0);
        }
    }

    // Vertex buffers the pipeline fetches fixed-function.
    const auto& offsets = commands["buffer_offsets"];
    const auto& strides = commands["vertex_strides"];
    for (const auto& vb : planned.plan->info()["vertex_buffers"].items()) {
        const auto binding = u32(vb["binding"], "vertex binding");
        const auto index = u32(vb["buffer_index"], "vertex buffer index");
        const auto& b = render_stages_[0].buffers.at(index);
        if (!b.vk_buffer) throw std::runtime_error("Metal draw: vertex buffer " + std::to_string(index) + " is not bound");
        VkDeviceSize offset = b.vk_offset;
        for (const auto& pair : offsets.items())
            if (u32(pair[0], "offset binding") == binding) offset = pair[1].as_u64().value_or(offset);
        VkDeviceSize stride = 0;
        bool dynamic_stride = vb["per_bind_stride"].as_bool().value_or(false);
        for (const auto& pair : strides.items())
            if (u32(pair[0], "stride binding") == binding) stride = pair[1].as_u64().value_or(0);
        device->vk.vkCmdBindVertexBuffers2(command, binding, 1, &b.vk_buffer, &offset, nullptr, dynamic_stride ? &stride : nullptr);
        bound_vertex_buffers_[binding < 31 ? binding : 0] = VK_NULL_HANDLE;   // the native path rebinds
    }

    const auto& call = commands["draw"];
    if (const auto* d = call.find("Draw")) {
        device->vk.vkCmdDraw(command, u32((*d)["vertex_count"], "vertex_count"), u32((*d)["instance_count"], "instance_count"),
                             u32((*d)["first_vertex"], "first_vertex"), u32((*d)["first_instance"], "first_instance"));
    } else if (const auto* d = call.find("DrawIndexed")) {
        if (!index_buffer) throw std::runtime_error("translated draw: an indexed draw without an index buffer");
        retain(index_buffer);
        device->vk.vkCmdBindIndexBuffer(command, index_buffer->buffer, (*d)["index_buffer_offset"].as_u64().value_or(0),
                                        static_cast<VkIndexType>(u32((*d)["index_type"], "index_type")));
        device->vk.vkCmdDrawIndexed(command, u32((*d)["index_count"], "index_count"), u32((*d)["instance_count"], "instance_count"),
                                    u32((*d)["first_index"], "first_index"),
                                    static_cast<std::int32_t>((*d)["vertex_offset"].as_i64().value_or(0)),
                                    u32((*d)["first_instance"], "first_instance"));
    } else if (const auto* d = call.find("DrawIndirect")) {
        if (!indirect) throw std::runtime_error("translated draw: an indirect draw without its arguments buffer");
        retain(indirect);
        device->vk.vkCmdDrawIndirect(command, indirect->buffer, (*d)["offset"].as_u64().value_or(0),
                                     u32((*d)["draw_count"], "draw_count"), u32((*d)["stride"], "stride"));
    } else if (const auto* d = call.find("DrawIndexedIndirect")) {
        if (!indirect || !index_buffer) throw std::runtime_error("translated draw: an indexed indirect draw without its buffers");
        retain(indirect);
        retain(index_buffer);
        device->vk.vkCmdBindIndexBuffer(command, index_buffer->buffer, (*d)["index_buffer_offset"].as_u64().value_or(0),
                                        static_cast<VkIndexType>(u32((*d)["index_type"], "index_type")));
        device->vk.vkCmdDrawIndexedIndirect(command, indirect->buffer, (*d)["offset"].as_u64().value_or(0),
                                            u32((*d)["draw_count"], "draw_count"), u32((*d)["stride"], "stride"));
    } else {
        throw std::runtime_error("Alchemy Metal: a translated pipeline's draw " + call.dump() + " is not implemented");
    }
}

void CommandBuffer::foreign_dispatch(const json::Value& dispatch, const std::shared_ptr<Buffer>& indirect) {
    require(EncoderKind::compute, "dispatch");
    auto& foreign = *foreign_compute_;
    const auto state = foreign_state(false);
    const auto planned = foreign.plan(state);
    const auto commands = planned.plan->dispatch(state, dispatch);
    auto& rt_bufs = foreign_runtime_buffers(*device);
    VkDeviceAddress root_table_addr{};
    if (!commands["root_table"].is_null()) {
        const auto& bytes = commands["root_table"]["bytes"];
        const auto raw_len = bytes.size();
        const auto alloc_len = std::max<std::size_t>((raw_len + 31) & ~std::size_t{31}, 64);
        const auto mem = upload(alloc_len, 32);
        std::memset(mem.pointer, 0, alloc_len);
        for (std::size_t bi = 0; bi < raw_len; ++bi)
            mem.pointer[bi] = static_cast<std::uint8_t>(bytes[bi].as_u64().value_or(0));
        // RootTable::SINK_HOST_OFFSET = 32 (entry 1, host field).
        if (alloc_len >= 40) write_u64_le(mem.pointer + 32, rt_bufs.sink_address);
        root_table_addr = mem.address;
    }
    VkDeviceAddress region_record_addr{};
    if (!commands["region_record"].is_null()) {
        const auto& rec = commands["region_record"];
        const auto mem = upload(32, 16);
        std::memset(mem.pointer, 0, 32);
        for (std::size_t bi = 0; bi < std::min<std::size_t>(rec.size(), 32); ++bi)
            mem.pointer[bi] = static_cast<std::uint8_t>(rec[bi].as_u64().value_or(0));
        region_record_addr = mem.address;
    }
    // The indirect-clamp prepass (group counts above the device's
    // maxComputeWorkGroupCount) is not recorded: its ClampScratch regions
    // dispatch from Metal's arguments directly, as native pipelines do
    // (CommandBuffer::dispatch_indirect). Counts within the limits are exact.
    const auto& clamp = commands["indirect_clamp"];
    const std::uint64_t clamp_source = clamp.is_null() ? 0 : clamp["source"]["offset"].as_u64().value_or(0);
    perf::add(perf::mtl_dispatches);
    if (!concurrent_ && dispatched_)
        barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    auto& pipeline = *planned.pipeline;
    const auto command = current_;
    bool bound = false;
    for (const auto& region : commands["regions"].items()) {
        // An indirect region reads Metal's arguments from the buffer
        // (IndirectArgs::Buffer, or ClampScratch read from the clamp's source
        // as above); the replay form is not implemented.
        const auto& where = region["indirect"];
        const auto* from_buffer = where.is_null() ? nullptr : where.find("Buffer");
        const bool from_clamp = !where.is_null() && where.as_string() && *where.as_string() == "ClampScratch" && !clamp.is_null();
        if (!where.is_null() && !from_buffer && !from_clamp)
            throw std::runtime_error("Alchemy Metal: a translated indirect dispatch region " + where.dump() + " is not implemented");
        const auto vk_pipeline = pipeline.compute(region);
        device->vk.vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, vk_pipeline);
        if (!bound) {
            foreign_bind(pipeline, planned.plan->info(), state, commands["descriptor_ranges"], commands["descriptor_bytes"],
                         VK_PIPELINE_BIND_POINT_COMPUTE);
            bound = true;
        }
        foreign_push(pipeline, region["push_constants"]);
        foreign_push_holes(pipeline, commands["push_holes"], root_table_addr, rt_bufs.status_address, region_record_addr);
        if (from_buffer || from_clamp) {
            if (!indirect) throw std::runtime_error("translated dispatch: an indirect region without its arguments buffer");
            retain(indirect);
            device->vk.vkCmdDispatchIndirect(command, indirect->buffer,
                                             from_buffer ? (*from_buffer)["offset"].as_u64().value_or(0) : clamp_source);
        } else {
            const auto& groups = region["group_count"];
            device->vk.vkCmdDispatch(command, u32(groups[0], "group x"), u32(groups[1], "group y"), u32(groups[2], "group z"));
        }
        bound_pipeline_ = vk_pipeline;
    }
    bound_layout_ = pipeline.layout();
    compute_stage_.dirty = true;
    dispatched_ = true;
}

} // namespace alchemy::metal
