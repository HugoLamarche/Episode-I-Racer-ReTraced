#include "renderer.h"
#include "png_text.h"

#include <chrono>

#include <SDL3/SDL.h>

#include <algorithm>
#include <functional>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>

namespace {

constexpr uint32_t AtrousIterations = 5; // keep in sync with ATROUS_ITERATIONS in common.slang
constexpr uint32_t MaxHistory = 256;
// Bindings (see common.slang): 0 TLAS, 1 frame constants, 2 the meter, 3.. storage images, the
// sky sampler, the HUD-less image, the mesh scene's buffers, the glare's images.
constexpr uint32_t MeterBinding = 2;
constexpr uint32_t FirstImageBinding = 3;
constexpr uint32_t SkySamplerBinding = 26;  // the only combined image sampler; storage images are 3..25
constexpr uint32_t HudlessBinding = 27;     // one more storage image, after the sampler
constexpr uint32_t FirstMeshBinding = 28;   // the mesh scene: vertices, indices, triangle materials,
constexpr uint32_t MeshBindingCount = 11;   // materials, texels, sky table, light list, material maps, groups,
                                            // moving lights, group transforms
constexpr uint32_t MaxMovingLights = 4096;
constexpr uint32_t FirstGlareBinding = FirstMeshBinding + MeshBindingCount; // the glare's images (4)
constexpr uint32_t TexturesBinding = FirstGlareBinding + 4; // the mesh textures (sampled images, an array)
constexpr uint32_t SamplersBinding = TexturesBinding + 1;    // their samplers: the 9 wrap pairs
constexpr uint32_t ClassicBinding = SamplersBinding + 1;   // the classic picture, and it encoded (storage images)
constexpr uint32_t BindingCount = ClassicBinding + 2;
constexpr uint32_t MaxMeshImages = 8192;
constexpr uint32_t ImageCount = SkySamplerBinding - FirstImageBinding;
constexpr VkExtent2D SkyViewExtent = {256, 128}; // SKY_VIEW_WIDTH/HEIGHT in common.slang
// DLSS samples them; frame generation copies depth/motion (tagged as only valid now).
constexpr VkImageUsageFlags UpscalerUsage =
    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

// UI layer: ImGui renders into it, the encode pass reads it, frame generation copies it.
constexpr VkImageUsageFlags UiUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

Streamline::Image slImage(const Image& image) {
    return {image.image, image.view, image.format, image.extent.width, image.extent.height, UpscalerUsage};
}

// Halton low-discrepancy sequence, for the DLSS sub-pixel jitter.
float halton(uint32_t index, uint32_t base) {
    float result = 0.0f, fraction = 1.0f;
    for (; index > 0; index /= base) {
        fraction /= float(base);
        result += fraction * float(index % base);
    }
    return result;
}

VkDeviceSize alignUp(VkDeviceSize value, VkDeviceSize alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

std::vector<uint32_t> readSpirv(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return {};
    size_t size = size_t(file.tellg());
    std::vector<uint32_t> code(size / sizeof(uint32_t));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(code.data()), std::streamsize(code.size() * sizeof(uint32_t)));
    return code;
}

void computeBarrier(VkCommandBuffer cmd) {
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
}

// Makes all earlier work visible to all later work (scene updates are rare and small).
void fullBarrier(VkCommandBuffer cmd) {
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
}

void copy4(float dst[4], const float src[4]) { std::memcpy(dst, src, sizeof(float) * 4); }

float halfToFloat(uint16_t h) {
    uint32_t sign = uint32_t(h & 0x8000) << 16, exponent = (h >> 10) & 0x1F, mantissa = h & 0x3FF;
    uint32_t bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else { // subnormal
            exponent = 127 - 15 + 1;
            while (!(mantissa & 0x400)) {
                mantissa <<= 1;
                --exponent;
            }
            bits = sign | (exponent << 23) | ((mantissa & 0x3FF) << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7F800000 | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 127 - 15) << 23) | (mantissa << 13);
    }
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

} // namespace

bool Renderer::init(Gpu& gpu, Streamline& streamline, const std::string& shaderDir) {
    streamline_ = &streamline;
    gpu_ = &gpu;

    for (Frame& frame : frames_) {
        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = gpu.queueFamily;
        VK_CHECK(vkCreateCommandPool(gpu.device, &poolInfo, nullptr, &frame.pool));

        VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocInfo.commandPool = frame.pool;
        allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = 1;
        VK_CHECK(vkAllocateCommandBuffers(gpu.device, &allocInfo, &frame.cmd));
        VK_CHECK(vkAllocateCommandBuffers(gpu.device, &allocInfo, &frame.sceneCmd));

        VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK_CHECK(vkCreateSemaphore(gpu.device, &semaphoreInfo, nullptr, &frame.imageAcquired));
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VK_CHECK(vkCreateFence(gpu.device, &fenceInfo, nullptr, &frame.inFlight));
    }
    for (View& view : views_) {
        for (Buffer& constants : view.constants) {
            constants = gpu.createBuffer(sizeof(FrameConstants), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true);
        }
    }
    VkQueryPoolCreateInfo queryInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    queryInfo.queryCount = QueriesPerFrame * FramesInFlight;
    VK_CHECK(vkCreateQueryPool(gpu.device, &queryInfo, nullptr, &queryPool_));

    // Eye adaptation's measure (the meter pass) and a host-visible copy per frame.
    meterBuffer_ = gpu.createBuffer(2 * 4 * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                    false);
    gpu.immediateSubmit([&](VkCommandBuffer cmd) { vkCmdFillBuffer(cmd, meterBuffer_.buffer, 0, VK_WHOLE_SIZE, 0); });
    for (Frame& frame : frames_) {
        VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufferInfo.size = meterBuffer_.size;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo allocInfo{};
        allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
        allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        VK_CHECK(vmaCreateBuffer(gpu.allocator, &bufferInfo, &allocInfo, &frame.meterReadback.buffer,
                                 &frame.meterReadback.allocation, &info));
        frame.meterReadback.mapped = info.pMappedData;
        frame.meterReadback.size = meterBuffer_.size;
    }

    // Sky-view LUT (filtered when sampled) and the sun/moon irradiance texel; size-independent.
    skyView_ = gpu.createImage(VK_FORMAT_R16G16B16A16_SFLOAT, SkyViewExtent,
                               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    skyLight_ = gpu.createImage(VK_FORMAT_R16G16B16A16_SFLOAT, {1, 1}, VK_IMAGE_USAGE_STORAGE_BIT);
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT; // azimuth wraps around
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VK_CHECK(vkCreateSampler(gpu.device, &samplerInfo, nullptr, &skySampler_));

    createMeshSamplers();
    if (!createPipelines(shaderDir)) return false;
    if (!createHostPass(shaderDir)) return false;
    createRenderTargets();
    createSwapchainSemaphores();
    setMeshScene(MeshScene{});
    return true;
}

void Renderer::shutdown() {
    if (!gpu_) return;
    VkDevice device = gpu_->device;
    vkDeviceWaitIdle(device);
    if (sceneRecording_) VK_CHECK(vkEndCommandBuffer(frames_[sceneSlot_].sceneCmd));
    retireMeshImages();
    if (micromap_) retiredMicromaps_.push_back({frameCounter_, micromap_}), micromap_ = VK_NULL_HANDLE;
    retire(micromapStorage_);
    retire(ommIndices_);
    freeRetired(true);
    destroyMeshSamplers();

    destroySwapchainSemaphores();
    destroyRenderTargets();
    destroyHostTargets();
    for (HostSlot& slot : hostSlots_) {
        if (slot.done) vkDestroyFence(device, slot.done, nullptr);
        if (slot.acquired) vkDestroySemaphore(device, slot.acquired, nullptr);
    }
    if (hostCommandPool_) vkDestroyCommandPool(device, hostCommandPool_, nullptr);
    if (hostPool_) vkDestroyDescriptorPool(device, hostPool_, nullptr);
    if (hostPipeline_) vkDestroyPipeline(device, hostPipeline_, nullptr);
    if (hostPipelineLayout_) vkDestroyPipelineLayout(device, hostPipelineLayout_, nullptr);
    if (hostSetLayout_) vkDestroyDescriptorSetLayout(device, hostSetLayout_, nullptr);
    gpu_->destroyImage(skyView_);
    gpu_->destroyImage(skyLight_);
    vkDestroySampler(device, skySampler_, nullptr);
    for (VkPipeline pipeline : {skyPipeline_, pathTracePipeline_, temporalPipeline_, atrousPipeline_, compositePipeline_,
                                encodePipeline_, glareDownPipeline_, glareBlurPipeline_, glareStreakPipeline_, meterPipeline_,
                                classicPipeline_}) {
        vkDestroyPipeline(device, pipeline, nullptr);
    }
    vkDestroyPipelineLayout(device, pipelineLayout_, nullptr);
    vkDestroyQueryPool(device, queryPool_, nullptr);
    vkDestroyDescriptorPool(device, descriptorPool_, nullptr);
    vkDestroyDescriptorSetLayout(device, setLayout_, nullptr);

    vkDestroyAccelerationStructureKHR(device, tlas_, nullptr);
    for (Blas& blas : meshBlases_) destroyBlas(blas);
    gpu_->destroyBuffer(meshBlasStorage_);
    for (Buffer* buffer : {&meshVertices_, &meshIndices_, &meshTriangleMaterials_, &meshMaterials_, &meshTexels_,
                           &meshSky_, &meshLights_, &meshMaps_, &meshGroups_, &meshMovingLights_, &meshGroupTransforms_,
                           &skinScratch_}) {
        gpu_->destroyBuffer(*buffer);
    }
    for (Frame& frame : frames_) gpu_->destroyBuffer(frame.meterReadback);
    if (serPipeline_) vkDestroyPipeline(gpu_->device, serPipeline_, nullptr), serPipeline_ = VK_NULL_HANDLE;
    if (serTable_.buffer) gpu_->destroyBuffer(serTable_);
    for (Buffer* buffer : {&meterBuffer_, &tlasScratch_, &instanceBuffer_, &tlasStorage_}) {
        gpu_->destroyBuffer(*buffer);
    }

    for (View& view : views_) {
        for (Buffer& constants : view.constants) gpu_->destroyBuffer(constants);
    }
    for (Frame& frame : frames_) {
        vkDestroyFence(device, frame.inFlight, nullptr);
        vkDestroySemaphore(device, frame.imageAcquired, nullptr);
        vkDestroyCommandPool(device, frame.pool, nullptr);
    }
    gpu_ = nullptr;
}

void Renderer::destroyBlas(Blas& blas) {
    vkDestroyAccelerationStructureKHR(gpu_->device, blas.handle, nullptr);
    gpu_->destroyBuffer(blas.storage);
    blas = {};
}

void Renderer::buildTlas() {
    Blas old{tlas_, tlasStorage_};
    retire(old);
    tlas_ = VK_NULL_HANDLE;
    tlasStorage_ = {};
    retire(instanceBuffer_);
    retire(tlasScratch_);

    // One instance per group of the mesh scene (its custom index), contiguous; the animated ones
    // are posed every frame (setMeshFrame). Mask MASK_OPAQUE (common.slang): the cutouts are not
    // opaque geometry, so the shaders alpha-test them.
    std::vector<VkAccelerationStructureInstanceKHR> instances;
    meshFirstInstance_ = 0;
    meshGroupInstances_.assign(meshBlases_.size(), UINT32_MAX);
    for (size_t g = 0; g < meshBlases_.size(); ++g) {
        if (!meshBlases_[g].handle) continue;
        meshGroupInstances_[g] = uint32_t(instances.size());
        VkAccelerationStructureDeviceAddressInfoKHR addressInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        addressInfo.accelerationStructure = meshBlases_[g].handle;
        VkAccelerationStructureInstanceKHR instance{};
        instance.transform.matrix[0][0] = instance.transform.matrix[1][1] = instance.transform.matrix[2][2] = 1.0f;
        if (g < meshTransforms_.size()) {
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 4; ++c) instance.transform.matrix[r][c] = meshTransforms_[g][size_t(r * 4 + c)];
        }
        instance.instanceCustomIndex = uint32_t(g);
        instance.mask = 0x01;
        instance.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                         (micromap_ && !ommOn_ ? VK_GEOMETRY_INSTANCE_DISABLE_OPACITY_MICROMAPS_EXT : 0u); // (F8: compared live)
        instance.accelerationStructureReference = vkGetAccelerationStructureDeviceAddressKHR(gpu_->device, &addressInfo);
        instances.push_back(instance);
    }
    meshInstanceCount_ = uint32_t(instances.size());
    tlasInstanceCount_ = uint32_t(instances.size());
    if (instances.empty()) instances.resize(1); // (an empty TLAS still needs its instance buffer)
    instanceBuffer_ = gpu_->createHostBufferWithData(
        instances.data(), instances.size() * sizeof(VkAccelerationStructureInstanceKHR),
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT); // the animated groups are posed (setMeshFrame)

    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geometry.geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    geometry.geometry.instances.data.deviceAddress = instanceBuffer_.address;
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    info.geometryCount = 1;
    info.pGeometries = &geometry;
    VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(gpu_->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info,
                                            &tlasInstanceCount_, &sizes);
    tlasStorage_ = gpu_->createBuffer(sizes.accelerationStructureSize,
                                      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                                          VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                      false);
    tlasScratch_ = gpu_->createBuffer(sizes.buildScratchSize,
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                      false, gpu_->asProperties.minAccelerationStructureScratchOffsetAlignment);
    VkAccelerationStructureCreateInfoKHR createInfo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    createInfo.buffer = tlasStorage_.buffer;
    createInfo.size = sizes.accelerationStructureSize;
    createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    VK_CHECK(vkCreateAccelerationStructureKHR(gpu_->device, &createInfo, nullptr, &tlas_));
    // Built every frame (recordTlasBuild).
}

void Renderer::recordTlasBuild(VkCommandBuffer cmd) {
    VkAccelerationStructureGeometryKHR instances{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    instances.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    instances.geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    instances.geometry.instances.data.deviceAddress = instanceBuffer_.address;
    VkAccelerationStructureBuildGeometryInfoKHR tlasInfo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    tlasInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlasInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    tlasInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlasInfo.geometryCount = 1;
    tlasInfo.pGeometries = &instances;
    tlasInfo.dstAccelerationStructure = tlas_;
    tlasInfo.scratchData.deviceAddress = tlasScratch_.address;
    VkAccelerationStructureBuildRangeInfoKHR tlasRange{tlasInstanceCount_, 0, 0, 0};
    const VkAccelerationStructureBuildRangeInfoKHR* tlasRangePointer = &tlasRange;
    vkCmdBuildAccelerationStructuresKHR(cmd, 1, &tlasInfo, &tlasRangePointer);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                  VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_SHADER_READ_BIT);
}

void Renderer::setMeshScene(const MeshScene& scene, bool keepHistory, const PreparedScene* prepared) {
    PreparedScene now;
    if (!prepared) now = prepareScene(scene, gpu_->omm), prepared = &now;
    for (Blas& blas : meshBlases_) retire(blas);
    retire(meshBlasStorage_); // (after the structures in it)
    for (Buffer* buffer : {&meshVertices_, &meshIndices_, &meshTriangleMaterials_, &meshMaterials_, &meshTexels_,
                           &meshSky_, &meshLights_, &meshMaps_, &meshGroups_, &meshMovingLights_, &meshGroupTransforms_,
                           &skinScratch_}) {
        retire(*buffer);
    }
    skinGroup_ = 0;
    skinDirty_ = false;
    meshVertexCount_ = uint32_t(scene.vertices.size());
    movingLights_.clear();
    movingLightCount_ = 0;
    movingLightPower_ = 0.0f;
    meshTriangles_ = scene.triangleCount();
    meshTransforms_.clear();
    meshFrameMaterials_.clear();
    skyWidth_ = scene.skyWidth;
    skyHeight_ = scene.skyHeight;

    // Every buffer gets at least one element so the descriptors stay valid without a scene.
    const VkBufferUsageFlags geometryUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                                             VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    auto upload = [&](const auto& items, VkBufferUsageFlags usage) {
        using Item = typename std::decay_t<decltype(items)>::value_type;
        if (!items.empty()) return uploadBuffer(items.data(), items.size() * sizeof(Item), usage);
        const Item one{};
        return uploadBuffer(&one, sizeof(Item), usage);
    };
    // (with room after them for the skinned group's vertices as they were last frame: their own
    // motion, for the motion vectors)
    previousSkin_.clear();
    previousSkinRoom_ = uint32_t(scene.skin.size());
    if (previousSkinRoom_) {
        std::vector<MeshVertex> withRoom(scene.vertices.size() + previousSkinRoom_);
        std::copy(scene.vertices.begin(), scene.vertices.end(), withRoom.begin());
        meshVertices_ = upload(withRoom, geometryUsage);
    } else {
        meshVertices_ = upload(scene.vertices, geometryUsage);
    }
    meshIndices_ = upload(scene.indices, geometryUsage);
    meshTriangleMaterials_ = upload(scene.triangleMaterials, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    preparedMips_ = &prepared->mips;
    buildMeshImages(scene); // (its textures as GPU images: each material their indices)
    meshMaterials_ = upload(withImages(scene.materials), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    meshTexels_ = upload(scene.texels, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    meshSky_ = upload(scene.skyTable, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    // The groups for the shaders (gMeshGroups): first triangle, opaque count, the rest, and 1
    // when its glowing triangles are among the moving lights (a placed group).
    std::vector<uint32_t> groups;
    for (const MeshGroup& group : scene.groups) {
        groups.insert(groups.end(), {group.firstTriangle, group.opaqueTriangles, group.nonOpaqueTriangles, 0u});
    }
    for (const MeshPlacedGroup& p : scene.placedGroups) groups[size_t(p.group) * 4 + 3] = 1u;
    meshGroups_ = upload(groups, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    // Each group's transform this frame (gMeshGroupTransforms, 3 rows; identity until posed)
    // and the moving lights (gMeshMovingLights: triangle and group pairs, then the cumulative
    // distribution), both written every frame.
    // (twice: this frame's, then the last frame's, for the moving parts' own motion)
    meshGroupCount_ = uint32_t(std::max<size_t>(scene.groups.size(), 1));
    previousTransforms_.clear();
    std::vector<float> transforms(size_t(meshGroupCount_) * 2 * 12, 0.0f);
    for (size_t g = 0; g < transforms.size() / 12; ++g) transforms[g * 12 + 0] = transforms[g * 12 + 5] = transforms[g * 12 + 10] = 1.0f;
    meshGroupTransforms_ = upload(transforms, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    meshMovingLights_ = upload(std::vector<uint32_t>(MaxMovingLights * 3, 0u), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    meshMaps_ = upload(scene.mapTexels, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    meshMapTexels_ = uint32_t(std::max<size_t>(scene.mapTexels.size(), 1));
    uploadMeshLights(scene);

    // A BLAS per group, over ranges of the index buffer: geometry 0 its opaque triangles, geometry 1
    // its cutout and translucent ones right after them (alpha-tested by the shaders, any-hit once
    // per triangle). All in one storage buffer, built together (one scratch buffer, one command):
    // a scene of the game's models has hundreds of groups.
    struct Build {
        size_t group = 0;
        VkAccelerationStructureGeometryKHR geometries[2]{};
        VkAccelerationStructureBuildRangeInfoKHR ranges[2]{};
        VkAccelerationStructureTrianglesOpacityMicromapEXT omm{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_TRIANGLES_OPACITY_MICROMAP_EXT};
        VkDeviceSize storageOffset = 0, storageSize = 0, scratchOffset = 0;
    };
    preparedMips_ = nullptr;
    buildOpacityMicromap(scene, *prepared); // (the cutouts' holes and solid parts, when the GPU has opacity micromaps)
    meshBlases_.assign(meshTriangles_ > 0 ? scene.groups.size() : 0, Blas{});
    std::vector<Build> builds;
    builds.reserve(meshBlases_.size());
    VkDeviceSize storageTotal = 0, scratchTotal = 0;
    const VkDeviceSize scratchAlign = std::max<VkDeviceSize>(gpu_->asProperties.minAccelerationStructureScratchOffsetAlignment, 1);
    auto alignUp = [](VkDeviceSize v, VkDeviceSize a) { return (v + a - 1) / a * a; };
    auto buildInfo = [this](Build& b) {
        VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                     (micromap_ ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_DISABLE_OPACITY_MICROMAPS_EXT : 0u); // (switched off live: F8)
        info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        info.geometryCount = 2;
        info.pGeometries = b.geometries;
        return info;
    };
    for (size_t g = 0; g < meshBlases_.size(); ++g) {
        const MeshGroup& group = scene.groups[g];
        if (group.triangleCount() == 0) continue;
        Build& b = builds.emplace_back();
        b.group = g;
        const uint32_t firsts[2] = {group.firstTriangle, group.firstTriangle + group.opaqueTriangles};
        const uint32_t counts[2] = {group.opaqueTriangles, group.nonOpaqueTriangles};
        for (int k = 0; k < 2; ++k) {
            VkAccelerationStructureGeometryKHR& geometry = b.geometries[k];
            geometry = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
            geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geometry.flags = k == 0 ? VK_GEOMETRY_OPAQUE_BIT_KHR : VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
            auto& triangles = geometry.geometry.triangles;
            triangles = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
            triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            triangles.vertexData.deviceAddress = meshVertices_.address;
            triangles.vertexStride = sizeof(MeshVertex);
            triangles.maxVertex = uint32_t(scene.vertices.size() - 1);
            triangles.indexType = VK_INDEX_TYPE_UINT32;
            triangles.indexData.deviceAddress = meshIndices_.address;
            // primitiveOffset: bytes into the index buffer.
            b.ranges[k] = {counts[k], firsts[k] * 3u * uint32_t(sizeof(uint32_t)), 0, 0};
            if (k == 1 && micromap_ && counts[1] > 0) {
                // Its triangles' micromaps (each its index, or a whole state), from its first one in the indices.
                b.omm.indexType = VK_INDEX_TYPE_UINT32;
                b.omm.indexBuffer.deviceAddress = ommIndices_.address + VkDeviceSize(firsts[1]) * sizeof(uint32_t);
                b.omm.indexStride = sizeof(uint32_t);
                b.omm.usageCountsCount = uint32_t(ommUsage_[g].size());
                b.omm.pUsageCounts = ommUsage_[g].data();
                b.omm.micromap = micromap_;
                triangles.pNext = &b.omm;
            }
        }
        const VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(b);
        VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        vkGetAccelerationStructureBuildSizesKHR(gpu_->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, counts, &sizes);
        b.storageOffset = alignUp(storageTotal, 256); // (an acceleration structure's offset: a multiple of 256)
        b.storageSize = sizes.accelerationStructureSize;
        storageTotal = b.storageOffset + b.storageSize;
        b.scratchOffset = alignUp(scratchTotal, scratchAlign);
        scratchTotal = b.scratchOffset + sizes.buildScratchSize;
    }
    if (!builds.empty()) {
        meshBlasStorage_ = gpu_->createBuffer(storageTotal,
                                              VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                              false);
        Buffer scratch = gpu_->createBuffer(std::max<VkDeviceSize>(scratchTotal, 1),
                                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false, scratchAlign);
        std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
        std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> ranges;
        infos.reserve(builds.size());
        ranges.reserve(builds.size());
        for (Build& b : builds) {
            VkAccelerationStructureCreateInfoKHR createInfo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
            createInfo.buffer = meshBlasStorage_.buffer;
            createInfo.offset = b.storageOffset;
            createInfo.size = b.storageSize;
            createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
            VK_CHECK(vkCreateAccelerationStructureKHR(gpu_->device, &createInfo, nullptr, &meshBlases_[b.group].handle));
            VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(b);
            info.dstAccelerationStructure = meshBlases_[b.group].handle;
            info.scratchData.deviceAddress = scratch.address + b.scratchOffset;
            infos.push_back(info);
            ranges.push_back(b.ranges);
        }
        VkCommandBuffer cmd = sceneCommands();
        // The uploads above were recorded into the same command buffer.
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_SHADER_READ_BIT);
        vkCmdBuildAccelerationStructuresKHR(cmd, uint32_t(infos.size()), infos.data(), ranges.data());
        retire(scratch);
    }
    // The skinned group's BLAS is built again every frame (recordSkinBuild): its own scratch.
    if (scene.skinGroup && scene.skinGroup < meshBlases_.size() && meshBlases_[scene.skinGroup].handle) {
        const MeshGroup& group = scene.groups[scene.skinGroup];
        skinGroup_ = scene.skinGroup;
        skinRanges_[0][0] = group.firstTriangle;
        skinRanges_[0][1] = group.opaqueTriangles;
        skinRanges_[1][0] = group.firstTriangle + group.opaqueTriangles;
        skinRanges_[1][1] = group.nonOpaqueTriangles;
        skinScratch_ = gpu_->createBuffer(VkDeviceSize(1) << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                          false, gpu_->asProperties.minAccelerationStructureScratchOffsetAlignment);
    }
    buildTlas();
    for (View& view : views_) {
        for (bool& dirty : view.descriptorsDirty) dirty = true;
    }
    if (!keepHistory) resetHistory();
}

void Renderer::setMeshFrame(const std::vector<std::array<float, 12>>& groupTransforms,
                            const std::vector<MeshMaterial>* materials) {
    meshTransforms_ = groupTransforms;
    if (materials) meshFrameMaterials_ = withImages(*materials);
}

void Renderer::setMeshSkin(uint32_t first, uint32_t count, const MeshVertex* vertices) {
    if (!skinGroup_ || !count || first + count > meshVertexCount_) return;
    skinFirst_ = first;
    skinVertices_.assign(vertices, vertices + count);
    skinDirty_ = true;
}

void Renderer::recordSkinBuild(VkCommandBuffer cmd) {
    VkAccelerationStructureGeometryKHR geometries[2]{};
    VkAccelerationStructureBuildRangeInfoKHR ranges[2]{};
    uint32_t counts[2]{};
    for (int i = 0; i < 2; ++i) {
        VkAccelerationStructureGeometryKHR& geometry = geometries[i];
        geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        geometry.flags = i == 0 ? VK_GEOMETRY_OPAQUE_BIT_KHR : VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
        auto& triangles = geometry.geometry.triangles;
        triangles = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
        triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        triangles.vertexData.deviceAddress = meshVertices_.address;
        triangles.vertexStride = sizeof(MeshVertex);
        triangles.maxVertex = meshVertexCount_ ? meshVertexCount_ - 1 : 0;
        triangles.indexType = VK_INDEX_TYPE_UINT32;
        triangles.indexData.deviceAddress = meshIndices_.address;
        ranges[i] = {skinRanges_[i][1], skinRanges_[i][0] * 3u * uint32_t(sizeof(uint32_t)), 0, 0};
        counts[i] = skinRanges_[i][1];
    }
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR; // (as it was first built)
    info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    info.geometryCount = 2;
    info.pGeometries = geometries;
    VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(gpu_->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, counts, &sizes);
    if (sizes.buildScratchSize > skinScratch_.size) return; // (1 MB: far more than a few joints need)
    info.dstAccelerationStructure = meshBlases_[skinGroup_].handle;
    info.scratchData.deviceAddress = skinScratch_.address;
    const VkAccelerationStructureBuildRangeInfoKHR* rangePointer = ranges;
    vkCmdBuildAccelerationStructuresKHR(cmd, 1, &info, &rangePointer);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                  VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
}

void Renderer::setMeshMovingLights(const std::vector<uint32_t>& lights, uint32_t count, float power) {
    movingLightCount_ = std::min<uint32_t>(count, MaxMovingLights);
    movingLightPower_ = movingLightCount_ ? power : 0.0f;
    movingLights_.assign(lights.begin(), lights.begin() + std::min<size_t>(lights.size(), size_t(MaxMovingLights) * 3));
}

void Renderer::updateMeshMaterials(const MeshScene& scene, uint32_t firstMapTexel, uint32_t mapTexels) {
    if (scene.materials.empty()) return;
    retire(meshMaterials_);
    retire(meshLights_);
    // Their maps' images: written again in place (those changed), or all made again (the maps moved).
    const bool inPlace = mapTexels && meshMaps_.buffer && scene.mapTexels.size() == meshMapTexels_ && firstMapTexel + mapTexels <= meshMapTexels_;
    if (inPlace) updateMeshImageMaps(scene, firstMapTexel, mapTexels);
    else if (mapTexels || !meshImagesBuilt_) buildMeshImages(scene);
    const std::vector<MeshMaterial> materials = withImages(scene.materials);
    meshMaterials_ = uploadBuffer(materials.data(), materials.size() * sizeof(MeshMaterial), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    if (inPlace) {
        // Those texels written in place (after every earlier frame's reads: sceneCommands).
        const VkDeviceSize size = VkDeviceSize(mapTexels) * sizeof(uint32_t);
        Buffer staging = gpu_->createHostBufferWithData(&scene.mapTexels[firstMapTexel], size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        VkBufferCopy region{0, VkDeviceSize(firstMapTexel) * sizeof(uint32_t), size};
        vkCmdCopyBuffer(sceneCommands(), staging.buffer, meshMaps_.buffer, 1, &region);
        retire(staging);
    } else if (mapTexels) {
        retire(meshMaps_);
        std::vector<uint32_t> maps = scene.mapTexels;
        if (maps.empty()) maps.push_back(0);
        meshMaps_ = uploadBuffer(maps.data(), maps.size() * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        meshMapTexels_ = uint32_t(maps.size());
    }
    uploadMeshLights(scene);
    for (View& view : views_) {
        for (bool& dirty : view.descriptorsDirty) dirty = true;
    }
}

// The glowing triangles (gMeshLights): their indices, then their cumulative distribution.
void Renderer::uploadMeshLights(const MeshScene& scene) {
    meshLightCount_ = uint32_t(scene.lightTriangles.size());
    meshLightPower_ = scene.lightPower;
    std::vector<uint32_t> data(scene.lightTriangles);
    for (float c : scene.lightCdf) {
        uint32_t bits;
        std::memcpy(&bits, &c, sizeof(bits));
        data.push_back(bits);
    }
    if (data.empty()) data.push_back(0);
    meshLights_ = uploadBuffer(data.data(), data.size() * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
}

VkCommandBuffer Renderer::sceneCommands() {
    if (!sceneRecording_) {
        // Submitted with the next frame; that slot's previous submission must be done first.
        sceneSlot_ = uint32_t(frameCounter_ % FramesInFlight);
        Frame& frame = frames_[sceneSlot_];
        VK_CHECK(vkWaitForFences(gpu_->device, 1, &frame.inFlight, VK_TRUE, UINT64_MAX));
        VK_CHECK(vkResetCommandBuffer(frame.sceneCmd, 0));
        VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(frame.sceneCmd, &beginInfo));
        fullBarrier(frame.sceneCmd); // earlier frames may still read what gets overwritten
        sceneRecording_ = true;
    }
    return frames_[sceneSlot_].sceneCmd;
}

Buffer Renderer::uploadBuffer(const void* data, VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer staging = gpu_->createHostBufferWithData(data, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    Buffer buffer = gpu_->createBuffer(size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
    VkBufferCopy region{0, 0, size};
    vkCmdCopyBuffer(sceneCommands(), staging.buffer, buffer.buffer, 1, &region);
    retire(staging);
    return buffer;
}

void Renderer::retire(Buffer& buffer) {
    if (buffer.buffer) retired_.push_back({frameCounter_, buffer, VK_NULL_HANDLE});
    buffer = {};
}

void Renderer::retire(Blas& blas) {
    if (blas.handle || blas.storage.buffer) retired_.push_back({frameCounter_, blas.storage, blas.handle});
    blas = {};
}

void Renderer::freeRetired(bool all) {
    // Frame N's fence has been waited on once frame N + FramesInFlight starts.
    auto done = [&](const Retired& r) { return all || frameCounter_ >= r.lastFrame + FramesInFlight; };
    for (Retired& r : retired_) {
        if (!done(r)) continue;
        vkDestroyAccelerationStructureKHR(gpu_->device, r.structure, nullptr);
        gpu_->destroyBuffer(r.buffer);
    }
    retired_.erase(std::remove_if(retired_.begin(), retired_.end(), done), retired_.end());
    for (auto& [frame, map] : retiredMicromaps_)
        if (map && (all || frameCounter_ >= frame + FramesInFlight)) vkDestroyMicromapEXT(gpu_->device, map, nullptr), map = VK_NULL_HANDLE;
    retiredMicromaps_.erase(std::remove_if(retiredMicromaps_.begin(), retiredMicromaps_.end(), [](const auto& r) { return !r.second; }),
                            retiredMicromaps_.end());
    for (auto& [frame, image] : retiredImages_)
        if (all || frameCounter_ >= frame + FramesInFlight) gpu_->destroyImage(image);
    retiredImages_.erase(std::remove_if(retiredImages_.begin(), retiredImages_.end(), [](const auto& r) { return !r.second.image; }),
                         retiredImages_.end());
}

// ---------------------------------------------------------------- the mesh textures as GPU images

namespace {

// sRGB (8 bits) to linear and back, for the colour textures' mipmaps (averaged in linear light).
float srgbByteToLinear(uint32_t v) {
    static const std::array<float, 256> table = [] { // (made once, whichever thread is first)
        std::array<float, 256> t{};
        for (int i = 0; i < 256; ++i) {
            const float c = float(i) / 255.0f;
            t[size_t(i)] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        return t;
    }();
    return table[v & 255u];
}

uint32_t linearToSrgbByte(float l) {
    l = std::clamp(l, 0.0f, 1.0f);
    const float c = l <= 0.0031308f ? l * 12.92f : 1.055f * std::pow(l, 1.0f / 2.4f) - 0.055f;
    return uint32_t(std::lround(c * 255.0f));
}

// The mip chain of an RGBA8 image (each level half the last, its texels the mean of 2 x 2; colour in linear light
// when srgb, alpha always linear).
std::vector<std::vector<uint32_t>> mipChain(const uint32_t* texels, uint32_t w, uint32_t h, bool srgb) {
    std::vector<std::vector<uint32_t>> levels;
    levels.emplace_back(texels, texels + size_t(w) * h);
    while (w > 1 || h > 1) {
        const uint32_t nw = std::max(1u, w / 2), nh = std::max(1u, h / 2);
        const std::vector<uint32_t>& src = levels.back();
        std::vector<uint32_t> dst(size_t(nw) * nh);
        for (uint32_t y = 0; y < nh; ++y)
            for (uint32_t x = 0; x < nw; ++x) {
                const uint32_t xs[2] = {std::min(2 * x, w - 1), std::min(2 * x + 1, w - 1)};
                const uint32_t ys[2] = {std::min(2 * y, h - 1), std::min(2 * y + 1, h - 1)};
                float sum[4] = {0, 0, 0, 0};
                for (uint32_t yy : ys)
                    for (uint32_t xx : xs) {
                        const uint32_t p = src[size_t(yy) * w + xx];
                        for (int c = 0; c < 4; ++c) {
                            const uint32_t v = (p >> (8 * c)) & 255u;
                            sum[c] += (srgb && c < 3) ? srgbByteToLinear(v) : float(v) / 255.0f;
                        }
                    }
                uint32_t out = 0;
                for (int c = 0; c < 4; ++c) {
                    const float mean = sum[c] * 0.25f;
                    const uint32_t v = (srgb && c < 3) ? linearToSrgbByte(mean) : uint32_t(std::lround(std::clamp(mean, 0.0f, 1.0f) * 255.0f));
                    out |= v << (8 * c);
                }
                dst[size_t(y) * nw + x] = out;
            }
        levels.push_back(std::move(dst));
        w = nw, h = nh;
    }
    return levels;
}

void mipBarrier(VkCommandBuffer cmd, VkImage image, VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = srcStage;
    barrier.srcAccessMask = srcAccess;
    barrier.dstStageMask = dstStage;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.imageMemoryBarrierCount = 1;
    dependency.pImageMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(cmd, &dependency);
}

} // namespace

void Renderer::writeMeshImage(Image& image, const uint32_t* texels, uint32_t w, uint32_t h, bool srgb, bool fresh) {
    std::vector<std::vector<uint32_t>> made;
    const std::vector<std::vector<uint32_t>>* found = nullptr;
    if (preparedMips_ && fresh)
        if (auto p = preparedMips_->find({texels, w, h, srgb}); p != preparedMips_->end()) found = &p->second;
    if (!found) made = mipChain(texels, w, h, srgb), found = &made;
    const std::vector<std::vector<uint32_t>>& levels = *found;
    VkDeviceSize total = 0;
    for (const auto& l : levels) total += l.size() * sizeof(uint32_t);
    std::vector<uint8_t> staged(static_cast<size_t>(total));
    std::vector<VkBufferImageCopy> regions;
    VkDeviceSize at = 0;
    uint32_t lw = w, lh = h;
    for (uint32_t i = 0; i < levels.size(); ++i) {
        std::memcpy(staged.data() + at, levels[i].data(), levels[i].size() * sizeof(uint32_t));
        VkBufferImageCopy r{};
        r.bufferOffset = at;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
        r.imageExtent = {lw, lh, 1};
        regions.push_back(r);
        at += levels[i].size() * sizeof(uint32_t);
        lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2);
    }
    Buffer staging = gpu_->createHostBufferWithData(staged.data(), total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    VkCommandBuffer cmd = sceneCommands();
    mipBarrier(cmd, image.image, fresh ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
               fresh ? VK_ACCESS_2_NONE : VK_ACCESS_2_MEMORY_READ_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
               fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cmd, staging.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()), regions.data());
    mipBarrier(cmd, image.image, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
               VK_ACCESS_2_MEMORY_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    retire(staging);
}

uint32_t Renderer::addMeshImage(const uint32_t* texels, uint32_t w, uint32_t h, bool srgb) {
    if (meshImages_.size() >= MaxMeshImages) return ~0u;
    uint32_t mips = 1;
    for (uint32_t s = std::max(w, h); s > 1; s /= 2) ++mips;
    Image image;
    image.format = srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {w, h};
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = image.format;
    info.extent = {w, h, 1};
    info.mipLevels = mips;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO;
    if (vmaCreateImage(gpu_->allocator, &info, &alloc, &image.image, &image.allocation, nullptr) != VK_SUCCESS) return ~0u;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = image.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = image.format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, 1};
    VK_CHECK(vkCreateImageView(gpu_->device, &view, nullptr, &image.view));
    writeMeshImage(image, texels, w, h, srgb, true);
    meshImages_.push_back(image);
    return uint32_t(meshImages_.size() - 1);
}

void Renderer::retireMeshImages() {
    for (Image& image : meshImages_) retiredImages_.push_back({frameCounter_, image});
    meshImages_.clear();
    albedoImages_.clear();
    mapImages_.clear();
    meshImagesBuilt_ = false;
}

void Renderer::buildMeshImages(const MeshScene& scene) {
    retireMeshImages();
    // Each texture once (the materials sharing it, and every frame of the animated ones: the flipbooks switch
    // a material's texture and maps every frame), by where it is: sRGB, its mipmaps averaged in linear light.
    auto addTexture = [&](uint32_t offset, uint32_t w, uint32_t h) {
        if (!w || !h || size_t(offset) + size_t(w) * h > scene.texels.size()) return;
        const std::array<uint32_t, 3> key{offset, w, h};
        if (!albedoImages_.count(key)) albedoImages_[key] = addMeshImage(&scene.texels[offset], w, h, true);
    };
    // A material's four maps (its own), as they are (the emissive one sRGB coded, decoded after filtering, as before).
    auto addMaps = [&](uint32_t offset, uint32_t w, uint32_t h) {
        const size_t texels = size_t(w) * h;
        if (!w || !h || size_t(offset) + 4 * texels > scene.mapTexels.size() || mapImages_.count(offset)) return;
        if (meshImages_.size() + 4 > MaxMeshImages) return;
        const uint32_t first = uint32_t(meshImages_.size());
        for (uint32_t k = 0; k < 4; ++k) addMeshImage(&scene.mapTexels[offset + k * texels], w, h, false);
        mapImages_[offset] = MapImages{first, w, h};
    };
    for (const MeshMaterial& m : scene.materials) {
        if (!(m.flags & MeshTextured)) continue;
        addTexture(m.texelOffset, m.width, m.height);
        addMaps(m.mapOffset, m.width, m.height);
    }
    for (const MeshFlipbook& flip : scene.flipbooks) {
        for (size_t k = 0; k < flip.frames.size(); ++k) {
            addTexture(flip.frames[k][0], flip.frames[k][1], flip.frames[k][2]);
            if (k < flip.frameMaps.size()) addMaps(flip.frameMaps[k], flip.frames[k][1], flip.frames[k][2]);
        }
    }
    meshImagesBuilt_ = true;
    for (View& view : views_)
        for (bool& dirty : view.descriptorsDirty) dirty = true;
}

void Renderer::updateMeshImageMaps(const MeshScene& scene, uint32_t first, uint32_t count) {
    for (const auto& [offset, maps] : mapImages_) {
        const uint32_t texels = maps.width * maps.height;
        if (offset + 4 * texels <= first || offset >= first + count) continue;
        if (size_t(offset) + 4 * texels > scene.mapTexels.size()) continue;
        for (uint32_t k = 0; k < 4; ++k)
            writeMeshImage(meshImages_[maps.first + k], &scene.mapTexels[offset + k * texels], maps.width, maps.height, false, false);
    }
}

std::vector<MeshMaterial> Renderer::withImages(const std::vector<MeshMaterial>& materials) const {
    std::vector<MeshMaterial> out = materials;
    // Each material's images as it is now (its texture and maps where they are: a flipbook's this frame).
    for (MeshMaterial& m : out) {
        m.albedoImage = m.mapImage = ~0u;
        if (!(m.flags & MeshTextured)) continue;
        if (auto a = albedoImages_.find({m.texelOffset, m.width, m.height}); a != albedoImages_.end()) m.albedoImage = a->second;
        if (auto b = mapImages_.find(m.mapOffset); b != mapImages_.end() && b->second.width == m.width && b->second.height == m.height)
            m.mapImage = b->second.first;
    }
    return out;
}

void Renderer::createMeshSamplers() {
    // Nine: each pair of the game's wrap modes (repeat, mirrored, clamped; u then v), all with the filter chosen.
    const VkSamplerAddressMode modes[3] = {VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    for (int i = 0; i < 9; ++i) {
        VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        info.magFilter = info.minFilter = VK_FILTER_LINEAR;
        info.addressModeU = modes[i % 3];
        info.addressModeV = modes[i / 3];
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        if (textureFilter_ == 0) {
            // Bilinear: the full-size texture only, as before.
            info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            info.maxLod = 0.0f;
        } else {
            info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
            info.maxLod = VK_LOD_CLAMP_NONE;
            if (textureFilter_ > 1) {
                info.anisotropyEnable = VK_TRUE;
                info.maxAnisotropy = float(std::min(textureFilter_, 16));
            }
        }
        VK_CHECK(vkCreateSampler(gpu_->device, &info, nullptr, &meshSamplers_[i]));
    }
}

void Renderer::destroyMeshSamplers() {
    for (VkSampler& s : meshSamplers_) {
        if (s) vkDestroySampler(gpu_->device, s, nullptr);
        s = VK_NULL_HANDLE;
    }
}

void Renderer::setTextureFilter(int filter) {
    filter = filter <= 0 ? 0 : filter == 1 ? 1 : filter <= 2 ? 2 : filter <= 4 ? 4 : filter <= 8 ? 8 : 16;
    if (filter == textureFilter_ && meshSamplers_[0]) return;
    textureFilter_ = filter;
    if (gpu_ && gpu_->device) {
        vkDeviceWaitIdle(gpu_->device); // (the samplers in use by frames in flight)
        destroyMeshSamplers();
        createMeshSamplers();
        for (View& view : views_)
            for (bool& dirty : view.descriptorsDirty) dirty = true;
    }
}

// ---------------------------------------------------------------- opacity micromaps (VK_EXT_opacity_micromap)

namespace {

// A micro-triangle's three corners from its index in a micromap, on the triangle's barycentric lattice (u the weight
// of vertex 1, v of vertex 2, in steps of 1 / 2^level). The Vulkan specification's order (Ray Traversal, "Ordering for
// micromap data"): at each level, two bits of the index choose the sub-triangle nearest vertex 0, the middle one
// (flipped), the one nearest vertex 1, or the one nearest vertex 2 (flipped). The curve enters a triangle at its first
// corner and leaves at its last, where the next one begins: so each one's corners are named here from its entry.
void microCorners(uint32_t index, uint32_t level, int corners[3][2]) {
    struct Point {
        int u, v;
    };
    const int n = 1 << level;
    Point first{0, 0}, second{n, 0}, last{0, n};
    for (int shift = int(level) * 2 - 2; shift >= 0; shift -= 2) {
        const auto middle = [](Point a, Point b) { return Point{(a.u + b.u) / 2, (a.v + b.v) / 2}; };
        const Point firstSecond = middle(first, second), secondLast = middle(second, last), lastFirst = middle(last, first);
        switch ((index >> shift) & 3u) {
        case 0: second = firstSecond, last = lastFirst; break;
        case 1: first = lastFirst, second = secondLast, last = firstSecond; break;
        case 2: first = firstSecond, last = secondLast; break;
        default: first = secondLast, second = lastFirst; break;
        }
    }
    const Point found[3] = {first, second, last};
    for (int c = 0; c < 3; ++c) corners[c][0] = found[c].u, corners[c][1] = found[c].v;
}

int wrapTexelIndex(int i, int n, bool mirror, bool clamp) {
    if (clamp) return std::min(std::max(i, 0), n - 1);
    if (!mirror) return ((i % n) + n) % n;
    const int period = 2 * n;
    const int k = ((i % period) + period) % period;
    return k < n ? k : period - 1 - k;
}

} // namespace

void Renderer::setOpacityMicromaps(bool on) {
    if (on == ommOn_) return;
    ommOn_ = on;
    if (micromap_) buildTlas(); // (the instances' flag: micromaps used or not)
}

PreparedScene Renderer::prepareScene(const MeshScene& scene, bool opacityMicromaps) {
    PreparedScene out;
    // The textures' and maps' mipmaps (as buildMeshImages takes them).
    auto mips = [&](const std::vector<uint32_t>& from, size_t offset, uint32_t w, uint32_t h, bool srgb) {
        if (!w || !h || offset + size_t(w) * h > from.size()) return;
        auto [at, fresh] = out.mips.try_emplace({from.data() + offset, w, h, srgb});
        if (fresh) at->second = mipChain(from.data() + offset, w, h, srgb);
    };
    auto maps = [&](uint32_t offset, uint32_t w, uint32_t h) {
        if (w && h && size_t(offset) + 4 * size_t(w) * h <= scene.mapTexels.size())
            for (size_t k = 0; k < 4; ++k) mips(scene.mapTexels, offset + k * w * h, w, h, false);
    };
    for (const MeshMaterial& m : scene.materials)
        if (m.flags & MeshTextured) mips(scene.texels, m.texelOffset, m.width, m.height, true), maps(m.mapOffset, m.width, m.height);
    for (const MeshFlipbook& flip : scene.flipbooks)
        for (size_t k = 0; k < flip.frames.size(); ++k) {
            mips(scene.texels, flip.frames[k][0], flip.frames[k][1], flip.frames[k][2], true);
            if (k < flip.frameMaps.size()) maps(flip.frameMaps[k], flip.frames[k][1], flip.frames[k][2]);
        }
    out.ommUsage.assign(scene.groups.size(), {});
    if (!opacityMicromaps || scene.triangleCount() == 0) return out;
    // The materials whose alpha changes (a flipbook's frames, a scrolling texture, a tint set at run time): the
    // shaders' test, every time, as before.
    std::vector<bool> moving(scene.materials.size(), false);
    for (const MeshFlipbook& f : scene.flipbooks)
        if (f.material < moving.size()) moving[f.material] = true;
    for (const MeshUvTrack& t : scene.uvTracks)
        if (t.material < moving.size()) moving[t.material] = true;
    // Each triangle's micromap (non-opaque geometry only): 4 states, 2 bits a micro-triangle; opaque or transparent
    // only where every texel its bilinear alpha can read agrees (>= 0.5 or not), else unknown (the shaders' test):
    // the same picture as without.
    std::vector<int32_t>& indices = out.ommIndices;
    indices.assign(scene.triangleCount(), VK_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_UNKNOWN_TRANSPARENT_EXT);
    std::vector<VkMicromapTriangleEXT>& triangles = out.ommTriangles;
    std::vector<uint8_t>& data = out.ommData;
    std::map<uint32_t, uint32_t>& usage = out.ommLevels; // level -> micromaps
    size_t &opaqueWhole = out.ommOpaque, &emptyWhole = out.ommEmpty, &mapped = out.ommMapped;
    size_t (&why)[4] = out.ommWhy; // (left to the shaders: animated, translucent, camera-hidden or not a cutout, tinted)
    for (size_t g = 0; g < scene.groups.size(); ++g) {
        const MeshGroup& group = scene.groups[g];
        if (g == scene.skinGroup && scene.skinGroup) continue; // (built again every frame: as before)
        std::map<uint32_t, uint32_t> groupUsage;
        for (uint32_t k = 0; k < group.nonOpaqueTriangles; ++k) {
            const uint32_t tri = group.firstTriangle + group.opaqueTriangles + k;
            const uint32_t mi = scene.triangleMaterials[tri];
            if (mi >= scene.materials.size()) continue;
            if (moving[mi]) {
                ++why[0];
                continue;
            }
            const MeshMaterial& m = scene.materials[mi];
            // A translucent one stops a ray by chance, its alpha's: certain only where that is 0 or 1 (and not one
            // that glows: its glowing layers are gathered by the shaders at every hit).
            const bool translucent = (m.flags & MeshTranslucent) != 0;
            if (translucent && m.emission > 0.0f) {
                ++why[1];
                continue;
            }
            if ((m.flags & MeshCameraHidden) || !(m.flags & (MeshCutout | MeshTranslucent))) {
                ++why[2];
                continue;
            }
            if (m.tint != 0) {
                ++why[3];
                continue;
            }
            if (!(m.flags & MeshTextured) || !m.width || !m.height || size_t(m.texelOffset) + size_t(m.width) * m.height > scene.texels.size())
                continue;
            const MeshVertex* v[3] = {&scene.vertices[scene.indices[tri * 3]], &scene.vertices[scene.indices[tri * 3 + 1]],
                                      &scene.vertices[scene.indices[tri * 3 + 2]]};
            // Its corners in texels (as the shaders sample: uv * size - 0.5).
            float tu[3], tv[3];
            for (int c = 0; c < 3; ++c) {
                tu[c] = (v[c]->uv[0] + m.uvOffset[0]) * float(m.width) - 0.5f;
                tv[c] = (v[c]->uv[1] + m.uvOffset[1]) * float(m.height) - 0.5f;
            }
            const float area = 0.5f * std::fabs((tu[1] - tu[0]) * (tv[2] - tv[0]) - (tu[2] - tu[0]) * (tv[1] - tv[0]));
            if (!(area < 1e7f)) continue;
            // (micro-triangles about a texel each, at most 4^6)
            uint32_t level = 0;
            while (level < 6 && float(1u << (2 * level)) < area) ++level;
            const uint32_t count = 1u << (2 * level), n = 1u << level;
            const bool mirrorU = (m.flags & MeshMirrorU) != 0, mirrorV = (m.flags & MeshMirrorV) != 0;
            const bool clampU = (m.flags & MeshClampU) != 0, clampV = (m.flags & MeshClampV) != 0;
            std::vector<uint8_t> states(count);
            bool allOpaque = true, allEmpty = true;
            for (uint32_t i = 0; i < count; ++i) {
                int corners[3][2];
                microCorners(i, level, corners);
                float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
                for (int c = 0; c < 3; ++c) {
                    const float bu = float(corners[c][0]) / float(n), bv = float(corners[c][1]) / float(n), bw = 1.0f - bu - bv;
                    const float x = tu[0] * bw + tu[1] * bu + tu[2] * bv, y = tv[0] * bw + tv[1] * bu + tv[2] * bv;
                    lo[0] = std::min(lo[0], x), hi[0] = std::max(hi[0], x), lo[1] = std::min(lo[1], y), hi[1] = std::max(hi[1], y);
                }
                // The texels its bilinear reads touch: from floor(lo) to floor(hi) + 1 (a safety margin of one more).
                const int x0 = int(std::floor(lo[0])) - 1, x1 = int(std::floor(hi[0])) + 2;
                const int y0 = int(std::floor(lo[1])) - 1, y1 = int(std::floor(hi[1])) + 2;
                uint8_t state = 2; // unknown
                if ((x1 - x0 + 1) * (y1 - y0 + 1) <= 1024) {
                    bool solid = true, empty = true;
                    for (int y = y0; y <= y1 && (solid || empty); ++y)
                        for (int x = x0; x <= x1 && (solid || empty); ++x) {
                            const int px = wrapTexelIndex(x, int(m.width), mirrorU, clampU), py = wrapTexelIndex(y, int(m.height), mirrorV, clampV);
                            const uint32_t alpha = scene.texels[m.texelOffset + size_t(py) * m.width + size_t(px)] >> 24;
                            // (a cutout: alpha >= 0.5 a hit; translucent: a hit for sure at 1, never at 0)
                            if (translucent ? alpha != 0u : alpha >= 128u) empty = false;
                            if (translucent ? alpha != 255u : alpha < 128u) solid = false;
                        }
                    state = solid ? 1 : empty ? 0 : 2;
                }
                states[i] = state;
                allOpaque = allOpaque && state == 1;
                allEmpty = allEmpty && state == 0;
            }
            if (allOpaque) {
                indices[tri] = VK_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_OPAQUE_EXT;
                ++opaqueWhole;
                continue;
            }
            if (allEmpty) {
                indices[tri] = VK_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_TRANSPARENT_EXT;
                ++emptyWhole;
                continue;
            }
            VkMicromapTriangleEXT t{};
            t.dataOffset = uint32_t(data.size());
            t.subdivisionLevel = uint16_t(level);
            t.format = VK_OPACITY_MICROMAP_FORMAT_4_STATE_EXT;
            const size_t bytes = std::max<size_t>(1, (size_t(count) * 2 + 7) / 8);
            data.resize(data.size() + bytes, 0);
            for (uint32_t i = 0; i < count; ++i) data[t.dataOffset + i / 4] |= uint8_t(states[i] << (2 * (i % 4)));
            indices[tri] = int32_t(triangles.size());
            triangles.push_back(t);
            ++usage[level];
            ++groupUsage[level];
            ++mapped;
        }
        for (const auto& [level, c] : groupUsage) out.ommUsage[g].push_back({c, level, VK_OPACITY_MICROMAP_FORMAT_4_STATE_EXT});
    }
    return out;
}

void Renderer::buildOpacityMicromap(const MeshScene& scene, const PreparedScene& prepared) {
    // (the last scene's)
    if (micromap_) retiredMicromaps_.push_back({frameCounter_, micromap_}), micromap_ = VK_NULL_HANDLE;
    retire(micromapStorage_);
    retire(ommIndices_);
    ommUsage_.assign(scene.groups.size(), {});
    ommMapped_ = 0;
    if (!gpu_->omm || meshTriangles_ == 0) return;
    if (prepared.ommIndices.empty()) return;
    ommUsage_ = prepared.ommUsage;
    const std::vector<int32_t>& indices = prepared.ommIndices;
    const std::vector<VkMicromapTriangleEXT>& triangles = prepared.ommTriangles;
    const std::vector<uint8_t>& data = prepared.ommData;
    const std::map<uint32_t, uint32_t>& usage = prepared.ommLevels;
    const size_t opaqueWhole = prepared.ommOpaque, emptyWhole = prepared.ommEmpty, mapped = prepared.ommMapped;
    const size_t (&why)[4] = prepared.ommWhy;
    // The indices whatever happens (special ones alone when no micromap is needed).
    ommIndices_ = uploadBuffer(indices.data(), indices.size() * sizeof(int32_t),
                               VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    ommMapped_ = mapped + opaqueWhole + emptyWhole;
    std::printf("Opacity micromaps: %zu cutout triangles mapped, %zu wholly solid, %zu wholly empty; left to the shaders: %zu animated, "
                "%zu glowing translucent, %zu camera-hidden or neither, %zu tinted\n",
                mapped, opaqueWhole, emptyWhole, why[0], why[1], why[2], why[3]);
    if (triangles.empty()) return;
    std::vector<VkMicromapUsageEXT> usages;
    for (const auto& [level, c] : usage) usages.push_back({c, level, VK_OPACITY_MICROMAP_FORMAT_4_STATE_EXT});
    const VkBufferUsageFlags input = VK_BUFFER_USAGE_MICROMAP_BUILD_INPUT_READ_ONLY_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    Buffer dataBuffer = uploadBuffer(data.data(), data.size(), input);
    Buffer triangleBuffer = uploadBuffer(triangles.data(), triangles.size() * sizeof(VkMicromapTriangleEXT), input);
    VkMicromapBuildInfoEXT info{VK_STRUCTURE_TYPE_MICROMAP_BUILD_INFO_EXT};
    info.type = VK_MICROMAP_TYPE_OPACITY_MICROMAP_EXT;
    info.flags = VK_BUILD_MICROMAP_PREFER_FAST_TRACE_BIT_EXT;
    info.mode = VK_BUILD_MICROMAP_MODE_BUILD_EXT;
    info.usageCountsCount = uint32_t(usages.size());
    info.pUsageCounts = usages.data();
    info.triangleArrayStride = sizeof(VkMicromapTriangleEXT);
    VkMicromapBuildSizesInfoEXT sizes{VK_STRUCTURE_TYPE_MICROMAP_BUILD_SIZES_INFO_EXT};
    vkGetMicromapBuildSizesEXT(gpu_->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &sizes);
    micromapStorage_ = gpu_->createBuffer(std::max<VkDeviceSize>(sizes.micromapSize, 1),
                                          VK_BUFFER_USAGE_MICROMAP_STORAGE_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false);
    const VkDeviceSize scratchAlign = std::max<VkDeviceSize>(gpu_->asProperties.minAccelerationStructureScratchOffsetAlignment, 256);
    Buffer scratch = gpu_->createBuffer(std::max<VkDeviceSize>(sizes.buildScratchSize, 1),
                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false, scratchAlign);
    VkMicromapCreateInfoEXT create{VK_STRUCTURE_TYPE_MICROMAP_CREATE_INFO_EXT};
    create.buffer = micromapStorage_.buffer;
    create.size = sizes.micromapSize;
    create.type = VK_MICROMAP_TYPE_OPACITY_MICROMAP_EXT;
    VK_CHECK(vkCreateMicromapEXT(gpu_->device, &create, nullptr, &micromap_));
    info.dstMicromap = micromap_;
    info.data.deviceAddress = dataBuffer.address;
    info.triangleArray.deviceAddress = triangleBuffer.address;
    info.scratchData.deviceAddress = scratch.address;
    VkCommandBuffer cmd = sceneCommands();
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_MICROMAP_BUILD_BIT_EXT,
                  VK_ACCESS_2_SHADER_READ_BIT);
    vkCmdBuildMicromapsEXT(cmd, 1, &info);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_MICROMAP_BUILD_BIT_EXT, VK_ACCESS_2_MICROMAP_WRITE_BIT_EXT,
                  VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_MICROMAP_READ_BIT_EXT);
    retire(dataBuffer);
    retire(triangleBuffer);
    retire(scratch);
}

bool Renderer::createPipelines(const std::string& shaderDir) {
    VkDevice device = gpu_->device;
    shaderStages_ = VK_SHADER_STAGE_COMPUTE_BIT | (gpu_->ser ? VK_SHADER_STAGE_RAYGEN_BIT_KHR : 0);

    VkDescriptorSetLayoutBinding bindings[BindingCount]{};
    for (uint32_t i = 0; i < BindingCount; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = shaderStages_;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    }
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    bindings[MeterBinding].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[SkySamplerBinding].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    for (uint32_t i = FirstMeshBinding; i < FirstMeshBinding + MeshBindingCount; ++i) {
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    bindings[TexturesBinding].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    bindings[TexturesBinding].descriptorCount = MaxMeshImages;
    bindings[SamplersBinding].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    bindings[SamplersBinding].descriptorCount = 9;
    // (the textures' array partly filled: a scene's own count)
    VkDescriptorBindingFlags bindingFlags[BindingCount]{};
    bindingFlags[TexturesBinding] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
    VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    flagsInfo.bindingCount = BindingCount;
    flagsInfo.pBindingFlags = bindingFlags;

    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.pNext = &flagsInfo;
    layoutInfo.bindingCount = BindingCount;
    layoutInfo.pBindings = bindings;
    VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &setLayout_));

    const uint32_t sets = FramesInFlight * MaxViews;
    VkDescriptorPoolSize poolSizes[] = {
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, sets},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, sets},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, (1 + MeshBindingCount) * sets},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, (ImageCount + 1 + 4 + 2) * sets},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, MaxMeshImages * sets},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 9 * sets},
    };
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = sets;
    poolInfo.poolSizeCount = uint32_t(std::size(poolSizes));
    poolInfo.pPoolSizes = poolSizes;
    VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &descriptorPool_));
    for (View& view : views_) {
        for (VkDescriptorSet& set : view.descriptorSets) {
            VkDescriptorSetAllocateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            setInfo.descriptorPool = descriptorPool_;
            setInfo.descriptorSetCount = 1;
            setInfo.pSetLayouts = &setLayout_;
            VK_CHECK(vkAllocateDescriptorSets(device, &setInfo, &set));
        }
    }

    VkPushConstantRange pushRange{shaderStages_, 0, 16};
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &setLayout_;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushRange;
    VK_CHECK(vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout_));

    auto createPipeline = [&](const char* name, VkPipeline& pipeline) {
        std::string path = shaderDir + name + ".spv";
        std::vector<uint32_t> code = readSpirv(path);
        if (code.empty()) {
            std::fprintf(stderr, "Failed to read shader %s\n", path.c_str());
            return false;
        }
        VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        moduleInfo.codeSize = code.size() * sizeof(uint32_t);
        moduleInfo.pCode = code.data();
        VkShaderModule module;
        VK_CHECK(vkCreateShaderModule(device, &moduleInfo, nullptr, &module));
        VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipelineInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipelineInfo.stage.module = module;
        pipelineInfo.stage.pName = "main";
        pipelineInfo.layout = pipelineLayout_;
        VK_CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline));
        vkDestroyShaderModule(device, module, nullptr);
        return true;
    };
    if (gpu_->ser) {
        // The path tracer with SER: a ray tracing pipeline of its ray generation shader alone (it traces with ray
        // queries; no hit or miss shaders), and a shader binding table of that one group.
        std::vector<uint32_t> code = readSpirv(shaderDir + "pathtraceSer.spv");
        if (code.empty()) {
            std::fprintf(stderr, "Failed to read shader %spathtraceSer.spv (SER off)\n", shaderDir.c_str());
            gpu_->ser = false;
        } else {
            VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            moduleInfo.codeSize = code.size() * sizeof(uint32_t);
            moduleInfo.pCode = code.data();
            VkShaderModule module;
            VK_CHECK(vkCreateShaderModule(device, &moduleInfo, nullptr, &module));
            VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            stage.stage = VK_SHADER_STAGE_RAYGEN_BIT_KHR;
            stage.module = module;
            stage.pName = "main";
            VkRayTracingShaderGroupCreateInfoKHR group{VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR};
            group.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
            group.generalShader = 0;
            group.closestHitShader = group.anyHitShader = group.intersectionShader = VK_SHADER_UNUSED_KHR;
            VkRayTracingPipelineCreateInfoKHR info{VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR};
            info.stageCount = 1;
            info.pStages = &stage;
            info.groupCount = 1;
            info.pGroups = &group;
            info.maxPipelineRayRecursionDepth = 1;
            if (gpu_->omm) info.flags |= VK_PIPELINE_CREATE_RAY_TRACING_OPACITY_MICROMAP_BIT_EXT; // (its acceleration structures may have them)
            info.layout = pipelineLayout_;
            VK_CHECK(vkCreateRayTracingPipelinesKHR(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &info, nullptr, &serPipeline_));
            vkDestroyShaderModule(device, module, nullptr);
            const VkPhysicalDeviceRayTracingPipelinePropertiesKHR& rt = gpu_->rtProperties;
            auto alignUp = [](VkDeviceSize v, VkDeviceSize a) { return a ? (v + a - 1) / a * a : v; };
            const VkDeviceSize stride = alignUp(rt.shaderGroupHandleSize, std::max(rt.shaderGroupHandleAlignment, 1u));
            const VkDeviceSize size = alignUp(stride, std::max(rt.shaderGroupBaseAlignment, 1u));
            std::vector<uint8_t> handle(rt.shaderGroupHandleSize);
            VK_CHECK(vkGetRayTracingShaderGroupHandlesKHR(device, serPipeline_, 0, 1, handle.size(), handle.data()));
            serTable_ = gpu_->createBuffer(size, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                           true, std::max(rt.shaderGroupBaseAlignment, 1u));
            std::memcpy(serTable_.mapped, handle.data(), handle.size());
            serRaygen_ = {serTable_.address, stride, stride};
            std::printf("Path tracer: a ray tracing pipeline (its ray generation shader)\n");
        }
    }
    return createPipeline("pathtrace", pathTracePipeline_) && createPipeline("temporal", temporalPipeline_) &&
           createPipeline("atrous", atrousPipeline_) && createPipeline("composite", compositePipeline_) &&
           createPipeline("encode", encodePipeline_) && createPipeline("meter", meterPipeline_) &&
           createPipeline("glareDown", glareDownPipeline_) && createPipeline("glareBlur", glareBlurPipeline_) &&
           createPipeline("glareStreak", glareStreakPipeline_) &&
           createPipeline("sky", skyPipeline_) && createPipeline("classic", classicPipeline_);
}

void Renderer::createRenderTargets() {
    // Shared, display size: the UI layer and the frame generation inputs.
    displayExtent_ = displayOverride_.width && displayOverride_.height ? displayOverride_ : gpu_->vkbSwapchain.extent;
    // UI layer: ImGui renders into it (dynamic rendering), the encode pass blends it in.
    ui_ = gpu_->createImage(VK_FORMAT_R8G8B8A8_UNORM, displayExtent_, UiUsage);
    hudlessEncoded_ = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, displayExtent_,
                                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    // Frame generation wants the HUD-less image in the backbuffer's format and colour space.
    hudless_ = gpu_->createImage(gpu_->vkbSwapchain.image_format, displayExtent_,
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                     VK_IMAGE_USAGE_SAMPLED_BIT);
    classic_ = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, displayExtent_, VK_IMAGE_USAGE_STORAGE_BIT);
    classicOut_ = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, displayExtent_,
                                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

    for (uint32_t v = 0; v < MaxViews; ++v) {
        View& view = views_[v];
        if (v >= viewCount_) {
            streamline_->releaseView(v);
            continue;
        }
        // The view outputs at window size. DLSS picks the render resolution for the current mode; without it,
        // render = output.
        view.outputExtent = displayExtent_;
        uint32_t renderWidth = 0, renderHeight = 0;
        view.dlssActive = streamline_->configureUpscaler(v, upscaleMode_, rayReconstruction_, view.outputExtent.width,
                                                         view.outputExtent.height, renderWidth, renderHeight);
        view.renderExtent = {renderWidth, renderHeight};
        VkExtent2D extent = view.renderExtent;
        auto storage = [&](VkFormat format) { return gpu_->createImage(format, extent, VK_IMAGE_USAGE_STORAGE_BIT); };
        view.noisy = storage(VK_FORMAT_R16G16B16A16_SFLOAT);
        view.albedo = storage(VK_FORMAT_R16G16B16A16_SFLOAT);
        view.atrousA = storage(VK_FORMAT_R16G16B16A16_SFLOAT);
        view.atrousB = storage(VK_FORMAT_R16G16B16A16_SFLOAT);
        view.accum = storage(VK_FORMAT_R32G32B32A32_SFLOAT);
        for (int i = 0; i < 2; ++i) {
            view.gbuffer[i] = storage(VK_FORMAT_R32G32B32A32_SFLOAT);
            view.historyColor[i] = storage(VK_FORMAT_R16G16B16A16_SFLOAT);
            view.historyMoments[i] = storage(VK_FORMAT_R16G16B16A16_SFLOAT);
        }
        // Upscaler interface; DLSS reads these through image views.
        view.color = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, extent, UpscalerUsage);
        view.depth = gpu_->createImage(VK_FORMAT_R32_SFLOAT, extent, UpscalerUsage);
        view.motion = gpu_->createImage(VK_FORMAT_R16G16_SFLOAT, extent, UpscalerUsage);
        if (view.dlssActive) {
            view.scaled = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, view.outputExtent, UpscalerUsage);
        }
        // DLSS Ray Reconstruction guides.
        view.diffuseAlbedo = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, extent, UpscalerUsage);
        view.specularAlbedo = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, extent, UpscalerUsage);
        view.normalRoughness = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, extent, UpscalerUsage);
        view.specularHitDistance = gpu_->createImage(VK_FORMAT_R16_SFLOAT, extent, UpscalerUsage);
        // Float output so the same blit feeds 8-bit SDR, 10-bit HDR10 and sRGB headset swapchains.
        view.output = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, view.outputExtent,
                                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        const VkExtent2D quarter{(view.outputExtent.width + 3) / 4, (view.outputExtent.height + 3) / 4};
        for (Image* image : {&view.glareA, &view.glareB, &view.glareSum, &view.glareS})
            *image = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, quarter, VK_IMAGE_USAGE_STORAGE_BIT);
        view.resetHistory = true;
    }
}

void Renderer::destroyRenderTargets() {
    presentEmptyFrames(EmptyPresentsToFree); // (DLSS resources let go with them)
    for (Image* image : {&ui_, &hudlessEncoded_, &hudless_, &classic_, &classicOut_}) gpu_->destroyImage(*image);
    for (View& view : views_) {
        for (Image* image : {&view.glareA, &view.glareB, &view.glareSum, &view.glareS}) gpu_->destroyImage(*image);
        for (Image* image : {&view.noisy, &view.albedo, &view.atrousA, &view.atrousB, &view.accum, &view.output,
                             &view.color, &view.depth, &view.motion, &view.scaled, &view.diffuseAlbedo,
                             &view.specularAlbedo, &view.normalRoughness, &view.specularHitDistance}) {
            gpu_->destroyImage(*image);
        }
        for (int i = 0; i < 2; ++i) {
            for (Image* image : {&view.gbuffer[i], &view.historyColor[i], &view.historyMoments[i]}) {
                gpu_->destroyImage(*image);
            }
        }
    }
}

void Renderer::createSwapchainSemaphores() {
    renderFinished_.resize(gpu_->swapchainImages.size());
    VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (VkSemaphore& semaphore : renderFinished_) {
        VK_CHECK(vkCreateSemaphore(gpu_->device, &semaphoreInfo, nullptr, &semaphore));
    }
}

void Renderer::destroySwapchainSemaphores() {
    for (VkSemaphore semaphore : renderFinished_) vkDestroySemaphore(gpu_->device, semaphore, nullptr);
    renderFinished_.clear();
}

void Renderer::writeDescriptors() {
    for (uint32_t v = 0; v < viewCount_; ++v)
        for (uint32_t f = 0; f < FramesInFlight; ++f) writeDescriptorSet(v, f);
}

void Renderer::writeDescriptorSet(uint32_t v, uint32_t f) {
    View& view = views_[v];
    view.descriptorsDirty[f] = false;
    uint32_t cur = f, prev = 1 - f;
    VkWriteDescriptorSetAccelerationStructureKHR asWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    asWrite.accelerationStructureCount = 1;
    asWrite.pAccelerationStructures = &tlas_;
    VkDescriptorBufferInfo uniformInfo{view.constants[f].buffer, 0, sizeof(FrameConstants)};
    VkDescriptorBufferInfo meterInfo{meterBuffer_.buffer, 0, VK_WHOLE_SIZE};
    const Image* images[ImageCount] = {
        &view.noisy,           &view.albedo,
        &view.gbuffer[cur],    &view.gbuffer[prev],
        &view.historyColor[cur], &view.historyColor[prev],
        &view.historyMoments[cur], &view.historyMoments[prev],
        &view.atrousA,         &view.atrousB,
        &view.accum,           &view.output,
        &view.color,           &view.depth,
        &view.motion,          view.dlssActive ? &view.scaled : &view.color,
        &view.diffuseAlbedo,   &view.specularAlbedo,
        &view.normalRoughness, &view.specularHitDistance,
        &skyView_,             &skyLight_,
        &ui_,
    };
    VkDescriptorImageInfo imageInfos[ImageCount];
    for (uint32_t i = 0; i < ImageCount; ++i) {
        imageInfos[i] = {VK_NULL_HANDLE, images[i]->view, VK_IMAGE_LAYOUT_GENERAL};
    }

    VkDescriptorImageInfo skySamplerInfo{skySampler_, skyView_.view, VK_IMAGE_LAYOUT_GENERAL};
    // The frame generation HUD-less image.
    VkDescriptorImageInfo hudlessInfo{VK_NULL_HANDLE, hudlessEncoded_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo meshInfos[MeshBindingCount] = {
        {meshVertices_.buffer, 0, VK_WHOLE_SIZE},          {meshIndices_.buffer, 0, VK_WHOLE_SIZE},
        {meshTriangleMaterials_.buffer, 0, VK_WHOLE_SIZE}, {meshMaterials_.buffer, 0, VK_WHOLE_SIZE},
        {meshTexels_.buffer, 0, VK_WHOLE_SIZE},           {meshSky_.buffer, 0, VK_WHOLE_SIZE},
        {meshLights_.buffer, 0, VK_WHOLE_SIZE},           {meshMaps_.buffer, 0, VK_WHOLE_SIZE},
        {meshGroups_.buffer, 0, VK_WHOLE_SIZE},           {meshMovingLights_.buffer, 0, VK_WHOLE_SIZE},
        {meshGroupTransforms_.buffer, 0, VK_WHOLE_SIZE},
    };
    VkDescriptorImageInfo glareInfos[4] = {{VK_NULL_HANDLE, view.glareA.view, VK_IMAGE_LAYOUT_GENERAL},
                                           {VK_NULL_HANDLE, view.glareB.view, VK_IMAGE_LAYOUT_GENERAL},
                                           {VK_NULL_HANDLE, view.glareSum.view, VK_IMAGE_LAYOUT_GENERAL},
                                           {VK_NULL_HANDLE, view.glareS.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[BindingCount]{};
    for (uint32_t i = 0; i < TexturesBinding; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = view.descriptorSets[f];
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        if (i == SkySamplerBinding) {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &skySamplerInfo;
        } else if (i == MeterBinding) {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = &meterInfo;
        } else if (i >= FirstGlareBinding) {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &glareInfos[i - FirstGlareBinding];
        } else if (i >= FirstMeshBinding) {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = &meshInfos[i - FirstMeshBinding];
        } else if (i == HudlessBinding) {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &hudlessInfo;
        } else if (i >= FirstImageBinding) {
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &imageInfos[i - FirstImageBinding];
        }
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    writes[0].pNext = &asWrite;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[1].pBufferInfo = &uniformInfo;
    // The mesh textures (as many as the scene has) and their samplers.
    uint32_t count = TexturesBinding;
    std::vector<VkDescriptorImageInfo> textureInfos;
    for (const Image& image : meshImages_) textureInfos.push_back({VK_NULL_HANDLE, image.view, VK_IMAGE_LAYOUT_GENERAL});
    if (!textureInfos.empty()) {
        VkWriteDescriptorSet& w = writes[count++];
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = view.descriptorSets[f];
        w.dstBinding = TexturesBinding;
        w.descriptorCount = uint32_t(textureInfos.size());
        w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        w.pImageInfo = textureInfos.data();
    }
    VkDescriptorImageInfo samplerInfos[9];
    for (int i = 0; i < 9; ++i) samplerInfos[i] = {meshSamplers_[i], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    if (meshSamplers_[0]) {
        VkWriteDescriptorSet& w = writes[count++];
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = view.descriptorSets[f];
        w.dstBinding = SamplersBinding;
        w.descriptorCount = 9;
        w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        w.pImageInfo = samplerInfos;
    }
    VkDescriptorImageInfo classicInfos[2] = {{VK_NULL_HANDLE, classic_.view, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, classicOut_.view, VK_IMAGE_LAYOUT_GENERAL}};
    for (uint32_t i = 0; i < 2; ++i) {
        VkWriteDescriptorSet& w = writes[count++];
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = view.descriptorSets[f];
        w.dstBinding = ClassicBinding + i;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w.pImageInfo = &classicInfos[i];
    }
    vkUpdateDescriptorSets(gpu_->device, count, writes, 0, nullptr);
}

void Renderer::setUpscaleMode(Streamline::UpscaleMode mode, bool rayReconstruction) {
    upscaleMode_ = mode;
    rayReconstruction_ = rayReconstruction;
    onSwapchainRecreated();
}

void Renderer::onSwapchainRecreated() {
    vkDeviceWaitIdle(gpu_->device);
    destroySwapchainSemaphores();
    destroyRenderTargets();
    createRenderTargets();
    createSwapchainSemaphores();
    writeDescriptors();
}

const char* Renderer::timerName(int pass) {
    static const char* names[TimerCount] = {"scene", "trace", "temporal", "atrous", "composite", "dlss", "ui+encode", "total"};
    return names[pass];
}

bool Renderer::saveScreenshot(const char* path, const std::vector<std::pair<std::string, std::string>>& texts) {
    std::vector<float> pixels;
    readOutput(pixels);
    VkExtent2D extent = displayedImage().extent;
    SDL_Surface* surface = SDL_CreateSurface(int(extent.width), int(extent.height), SDL_PIXELFORMAT_RGBA32);
    for (uint32_t y = 0; y < extent.height; ++y) {
        uint8_t* row = static_cast<uint8_t*>(surface->pixels) + size_t(y) * surface->pitch;
        for (uint32_t x = 0; x < extent.width * 4; ++x) {
            row[x] = uint8_t(std::clamp(pixels[size_t(y) * extent.width * 4 + x], 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    }
    bool ok = SDL_SavePNG(surface, path);
    if (!ok) std::fprintf(stderr, "Screenshot failed: %s\n", SDL_GetError());
    if (ok && !texts.empty() && !png_text::add(path, texts)) std::fprintf(stderr, "Screenshot: its texts not added\n");
    SDL_DestroySurface(surface);
    return ok;
}

void Renderer::readOutput(std::vector<float>& rgba) {
    std::vector<uint16_t> halves;
    readHalves(displayedImage(), halves);
    rgba.resize(halves.size());
    for (size_t i = 0; i < rgba.size(); ++i) rgba[i] = halfToFloat(halves[i]);
}

void Renderer::readHalves(const Image& output, std::vector<uint16_t>& rgba) {
    vkDeviceWaitIdle(gpu_->device);
    VkExtent2D extent = output.extent;
    VkDeviceSize size = VkDeviceSize(extent.width) * extent.height * 4 * sizeof(uint16_t);
    // Gpu::createBuffer only offers write-combined host memory; readback wants random access.
    Buffer readback;
    VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufferInfo.size = size;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
    allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    VK_CHECK(vmaCreateBuffer(gpu_->allocator, &bufferInfo, &allocInfo, &readback.buffer, &readback.allocation, &info));
    readback.mapped = info.pMappedData;

    gpu_->immediateSubmit([&](VkCommandBuffer cmd) {
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {extent.width, extent.height, 1};
        vkCmdCopyImageToBuffer(cmd, output.image, VK_IMAGE_LAYOUT_GENERAL, readback.buffer, 1, &region);
    });
    VK_CHECK(vmaInvalidateAllocation(gpu_->allocator, readback.allocation, 0, VK_WHOLE_SIZE));

    const uint16_t* src = static_cast<const uint16_t*>(readback.mapped);
    rgba.assign(src, src + size_t(extent.width) * extent.height * 4);
    vmaDestroyBuffer(gpu_->allocator, readback.buffer, readback.allocation);
}

bool Renderer::drawFrame(FrameConstants constants, const UiRecorder& recordUi) {
    return drawViews(&constants, recordUi);
}

// Fills the renderer-owned constants of one view (previous camera, jitter, sizes),
// hands the cameras to DLSS and uploads the constants for this frame slot.
void Renderer::prepareView(uint32_t v, FrameConstants constants, uint32_t frameSlot) {
    View& view = views_[v];
    VkExtent2D extent = view.renderExtent;
    {
        // A cut (the camera jumped, turned sharply or zoomed in one frame): the old history no
        // longer matches anything on screen.
        auto delta = [&](const float* a, const float* b) {
            float d[3] = {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
            return std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        };
        auto length3 = [](const float* a) { return std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]); };
        const float* f0 = view.prevCam[3];
        const float* f1 = constants.camForward;
        float turn = (f0[0] * f1[0] + f0[1] * f1[1] + f0[2] * f1[2]) / std::max(length3(f0) * length3(f1), 1e-6f);
        float zoom = length3(constants.camUp) / std::max(length3(view.prevCam[2]), 1e-6f);
        if (delta(constants.camPos, view.prevCam[0]) > 12.0f || turn < 0.8f || zoom > 1.3f || zoom < 1.0f / 1.3f)
            view.resetHistory = true;
    }
    if (view.resetHistory) {
        copy4(view.prevCam[0], constants.camPos);
        copy4(view.prevCam[1], constants.camRight);
        copy4(view.prevCam[2], constants.camUp);
        copy4(view.prevCam[3], constants.camForward);
    }
    // Streamline wants both cameras as unit axes plus the projection's extents.
    auto cameraState = [](const float pos[4], const float right[4], const float up[4], const float forward[4]) {
        Streamline::CameraState s{};
        float halfWidth = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
        float halfHeight = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        for (int i = 0; i < 3; ++i) {
            s.pos[i] = pos[i];
            s.right[i] = right[i] / halfWidth;
            s.up[i] = up[i] / halfHeight;
            s.forward[i] = forward[i];
        }
        // forward goes through the frustum centre: split it into the unit view axis and the
        // off-centre tangents.
        float axis[3] = {s.right[1] * s.up[2] - s.right[2] * s.up[1], s.right[2] * s.up[0] - s.right[0] * s.up[2],
                         s.right[0] * s.up[1] - s.right[1] * s.up[0]};
        float sign = axis[0] * forward[0] + axis[1] * forward[1] + axis[2] * forward[2] < 0.0f ? -1.0f : 1.0f;
        for (int i = 0; i < 3; ++i) s.forward[i] = axis[i] * sign;
        s.tanCenter[0] = forward[0] * s.right[0] + forward[1] * s.right[1] + forward[2] * s.right[2];
        s.tanCenter[1] = forward[0] * s.up[0] + forward[1] * s.up[1] + forward[2] * s.up[2];
        s.tanHalf[0] = halfWidth;
        s.tanHalf[1] = halfHeight;
        return s;
    };
    Streamline::CameraState currentCamera =
        cameraState(constants.camPos, constants.camRight, constants.camUp, constants.camForward);
    Streamline::CameraState previousCamera =
        cameraState(view.prevCam[0], view.prevCam[1], view.prevCam[2], view.prevCam[3]);
    copy4(constants.prevCamPos, view.prevCam[0]);
    copy4(constants.prevCamRight, view.prevCam[1]);
    copy4(constants.prevCamUp, view.prevCam[2]);
    copy4(constants.prevCamForward, view.prevCam[3]);
    copy4(view.prevCam[0], constants.camPos);
    copy4(view.prevCam[1], constants.camRight);
    copy4(view.prevCam[2], constants.camUp);
    copy4(view.prevCam[3], constants.camForward);

    // DLSS: Halton(2,3) sub-pixel jitter with enough phases to cover the upscale ratio.
    float jitterX = 0.0f, jitterY = 0.0f;
    if (view.dlssActive) {
        float ratio = float(view.outputExtent.width) / float(extent.width);
        uint32_t phases = std::max(8u, uint32_t(std::ceil(8.0f * ratio * ratio)));
        uint32_t index = uint32_t(frameCounter_ % phases) + 1;
        jitterX = halton(index, 2) - 0.5f;
        jitterY = halton(index, 3) - 0.5f;
        constants.jitter[0] = jitterX;
        constants.jitter[1] = jitterY;
        constants.jitter[2] = 1.0f;
    }
    constants.output[0] = view.outputExtent.width;
    constants.output[1] = view.outputExtent.height;
    // DLSS wants the jitter as the shift applied to the projection, i.e. the opposite of
    // the sample offset the rays use. Measured with --stability: with +offset, DLSS-RR
    // output shook (frame-to-frame change 1.48 vs 0.17 with -offset, static scene).
    streamline_->setConstants(v, currentCamera, previousCamera, -jitterX, -jitterY, extent.width, extent.height,
                              view.resetHistory);
    constants.frame[2] = extent.width;
    constants.frame[3] = extent.height;
    constants.flags[1] = uint32_t(frameCounter_);
    constants.flags[2] = MaxHistory;
    constants.flags[3] = view.resetHistory ? 1u : 0u;
    constants.view[1] = uiBlended_ ? 1u : 0u;
    constants.view[2] = 0;
    constants.view[3] = v;
    constants.mesh[0] = meshFirstInstance_;
    constants.mesh[1] = meshInstanceCount_;
    constants.mesh[2] = skyWidth_;
    constants.mesh[3] = skyHeight_;
    constants.quality[2] = meshGroupCount_; // (gMeshGroupTransforms' halves: this frame's, the last frame's)
    // The skinned group's last frame vertices (after the others): its group, its first vertex, how
    // many, where the last frame's start.
    const bool skinPrevious = skinGroup_ && !skinVertices_.empty() && skinVertices_.size() <= previousSkinRoom_;
    constants.skinMotion[0] = skinPrevious ? skinGroup_ : 0u;
    constants.skinMotion[1] = skinFirst_;
    constants.skinMotion[2] = skinPrevious ? uint32_t(skinVertices_.size()) : 0u;
    constants.skinMotion[3] = meshVertexCount_;
    constants.meshLights[0] = meshLightCount_;
    std::memcpy(&constants.meshLights[1], &meshLightPower_, sizeof(float));
    constants.meshLights[2] = movingLightCount_;
    std::memcpy(&constants.meshLights[3], &movingLightPower_, sizeof(float));
    view.resetHistory = false;
    Buffer& buffer = view.constants[frameSlot];
    std::memcpy(buffer.mapped, &constants, sizeof(constants));
    VK_CHECK(vmaFlushAllocation(gpu_->allocator, buffer.allocation, 0, VK_WHOLE_SIZE));
    if (view.descriptorsDirty[frameSlot]) writeDescriptorSet(v, frameSlot); // this slot's sets are idle now
}

bool Renderer::drawViews(const FrameConstants* viewConstants, const UiRecorder& recordUi) {
    VkDevice device = gpu_->device;
    uint32_t frameSlot = uint32_t(frameCounter_ % FramesInFlight);
    Frame& frame = frames_[frameSlot];
    const auto waitStart = std::chrono::steady_clock::now();
    VK_CHECK(vkWaitForFences(device, 1, &frame.inFlight, VK_TRUE, UINT64_MAX));
    waitMs_ = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - waitStart).count();
    freeRetired(false);
    if (frame.meterReadbackPending) {
        // Eye adaptation's measure, a frame or two old.
        VK_CHECK(vmaInvalidateAllocation(gpu_->allocator, frame.meterReadback.allocation, 0, VK_WHOLE_SIZE));
        const float* meter = static_cast<const float*>(frame.meterReadback.mapped);
        if (meter[1] > 0.0f) {
            sceneLogLuminance_ = meter[0] / meter[1];
            sceneMetered_ = true;
        }
        if (meter[6] > 0.5f && meter[6] < 8.5f) {
            // Round the camera: one eighth of the 64 rays a frame; the mean of the last of each eighth.
            const int part = int(meter[6] + 0.5f) - 1;
            // (sums over the rays that counted: not those that met something moving)
            aroundParts_[part][0] = meter[5];
            aroundParts_[part][1] = meter[7];
            aroundSeen_ |= 1u << part;
            if (aroundSeen_ == 0xFFu) {
                float open = 0.0f, counted = 0.0f;
                for (const auto& p : aroundParts_) open += p[0], counted += p[1];
                if (counted > 0.5f) openAround_ = open / counted; // (else, all on something moving: as it was)
            }
        }
        frame.meterReadbackPending = false;
    }

    // This slot's previous timestamps are complete once its fence has signalled.
    const uint32_t queryBase = frameSlot * QueriesPerFrame;
    if (queryWritten_[frameSlot]) {
        uint64_t stamps[QueriesPerFrame];
        if (vkGetQueryPoolResults(device, queryPool_, queryBase, QueriesPerFrame, sizeof(stamps), stamps,
                                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            float period = gpu_->timestampPeriodNs * 1e-6f;
            for (int i = 0; i < TimerTotal; ++i) {
                float ms = float(stamps[i + 1] - stamps[i]) * period;
                gpuMs_[i] += (ms - gpuMs_[i]) * 0.05f;
            }
            float total = float(stamps[QueriesPerFrame - 1] - stamps[0]) * period;
            gpuMs_[TimerTotal] += (total - gpuMs_[TimerTotal]) * 0.05f;
        }
    }

    uint32_t imageIndex = 0;
    const bool presents = presenting_ || emptyPresentsLeft_ > 0;
    if (!presenting_ && emptyPresentsLeft_ > 0) --emptyPresentsLeft_;
    if (presents) {
        const auto acquireStart = std::chrono::steady_clock::now();
        VkResult acquire = vkAcquireNextImageKHR(device, gpu_->vkbSwapchain.swapchain, UINT64_MAX,
                                                 frame.imageAcquired, VK_NULL_HANDLE, &imageIndex);
        waitMs_ += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - acquireStart).count();
        if (acquire == VK_ERROR_OUT_OF_DATE_KHR) return false;
        if (acquire != VK_SUBOPTIMAL_KHR) VK_CHECK(acquire);
    }
    VK_CHECK(vkResetFences(device, 1, &frame.inFlight));

    for (uint32_t v = 0; v < viewCount_; ++v) prepareView(v, viewConstants[v], frameSlot);

    VkImage swapchainImage = presents ? gpu_->swapchainImages[imageIndex] : VK_NULL_HANDLE;
    VkCommandBuffer cmd = frame.cmd;
    VK_CHECK(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cmd, &beginInfo));

    // The previous frame's passes and blit must be done with the shared images, and its
    // ray queries with the acceleration structures rebuilt below.
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT |
                           VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                  VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                      VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);

    vkCmdResetQueryPool(cmd, queryPool_, queryBase, QueriesPerFrame);
    auto timestamp = [&](uint32_t index) {
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, queryPool_, queryBase + index);
    };
    timestamp(0);

    // Every view runs the whole pipeline with its own targets and history; the per-pass
    // timers measure the first view, the total covers all of them.
    for (uint32_t v = 0; v < viewCount_; ++v) {
        View& view = views_[v];
        const FrameConstants& constants = viewConstants[v];
        VkDescriptorSet set = view.descriptorSets[frameSlot];
        auto bindSet = [&] { vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &set, 0, nullptr); };
        auto stamp = [&](uint32_t index) {
            if (v == 0) timestamp(index);
        };
        auto dispatch = [&](VkPipeline pipeline, uint32_t iteration, VkExtent2D size = {}) {
            if (size.width == 0) size = view.renderExtent;
            uint32_t push[4] = {iteration, size.width, size.height, 0};
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            vkCmdPushConstants(cmd, pipelineLayout_, shaderStages_, 0, sizeof(push), push);
            vkCmdDispatch(cmd, (size.width + 7) / 8, (size.height + 7) / 8, 1);
            computeBarrier(cmd);
        };
        bindSet();
        if (v == 0) {
            // The mesh scene's animated groups and scrolling textures for this frame.
            bool posed = false;
            for (size_t g = 1; g < meshGroupInstances_.size() && g < meshTransforms_.size(); ++g) {
                if (meshGroupInstances_[g] == UINT32_MAX) continue;
                float rows[12];
                std::memcpy(rows, meshTransforms_[g].data(), sizeof(rows));
                vkCmdUpdateBuffer(cmd, instanceBuffer_.buffer,
                                  VkDeviceSize(meshGroupInstances_[g]) * sizeof(VkAccelerationStructureInstanceKHR),
                                  sizeof(rows), rows);
                posed = true;
            }
            // The same transforms for the shaders (moving lights), and the moving lights.
            if (meshGroupTransforms_.buffer && !meshTransforms_.empty()) {
                // This frame's in the first half; the last frame's in the second (the same at first).
                const size_t half = size_t(meshGroupCount_) * 48;
                if (previousTransforms_.size() != meshTransforms_.size()) previousTransforms_ = meshTransforms_;
                // (what was put away last frame, an effect's copy just drawn: no motion, not from where those wait)
                for (size_t g = 0; g < meshTransforms_.size(); ++g)
                    if (previousTransforms_[g][7] < -1e5f) previousTransforms_[g] = meshTransforms_[g];
                for (int which = 0; which < 2; ++which) {
                    const auto& rows = which == 0 ? meshTransforms_ : previousTransforms_;
                    const size_t bytes = std::min<size_t>(rows.size() * 48, half);
                    const VkDeviceSize base = which == 0 ? 0 : half;
                    if (base + bytes > meshGroupTransforms_.size) continue;
                    for (size_t offset = 0; offset < bytes; offset += 65536) {
                        vkCmdUpdateBuffer(cmd, meshGroupTransforms_.buffer, base + offset, std::min<size_t>(65536, bytes - offset),
                                          reinterpret_cast<const uint8_t*>(rows.data()) + offset);
                    }
                }
                previousTransforms_ = meshTransforms_;
                posed = true;
            }
            if (meshMovingLights_.buffer && !movingLights_.empty()) {
                const size_t bytes = movingLights_.size() * sizeof(uint32_t);
                for (size_t offset = 0; offset < bytes; offset += 65536) {
                    vkCmdUpdateBuffer(cmd, meshMovingLights_.buffer, offset, std::min<size_t>(65536, bytes - offset),
                                      reinterpret_cast<const uint8_t*>(movingLights_.data()) + offset);
                }
                posed = true;
            }
            const size_t materialBytes = meshFrameMaterials_.size() * sizeof(MeshMaterial);
            if (!meshFrameMaterials_.empty() && materialBytes <= meshMaterials_.size) {
                for (size_t offset = 0; offset < materialBytes; offset += 65536) { // (at most 64 KB an update)
                    vkCmdUpdateBuffer(cmd, meshMaterials_.buffer, offset, std::min<size_t>(65536, materialBytes - offset),
                                      reinterpret_cast<const uint8_t*>(meshFrameMaterials_.data()) + offset);
                }
                posed = true;
            }
            // The skinned group's vertices (a character's joints, the pods' cables and binder), placed
            // for this frame; and the last frame's after all the others (the same when they did not move).
            const bool skinning = skinGroup_ && skinDirty_ && !skinVertices_.empty();
            auto putSkin = [&](const std::vector<MeshVertex>& vertices, uint32_t at) {
                const size_t bytes = vertices.size() * sizeof(MeshVertex);
                for (size_t offset = 0; offset < bytes; offset += 65536) {
                    vkCmdUpdateBuffer(cmd, meshVertices_.buffer, VkDeviceSize(at) * sizeof(MeshVertex) + offset,
                                      std::min<size_t>(65536, bytes - offset), reinterpret_cast<const uint8_t*>(vertices.data()) + offset);
                }
            };
            const bool previousFits = !skinVertices_.empty() && skinVertices_.size() <= previousSkinRoom_;
            if (skinning) {
                if (previousFits) putSkin(previousSkin_.size() == skinVertices_.size() ? previousSkin_ : skinVertices_, meshVertexCount_);
                putSkin(skinVertices_, skinFirst_);
                previousSkin_ = skinVertices_;
                skinDirty_ = false;
                posed = true;
                previousSkinStill_ = false;
            } else if (skinGroup_ && previousFits && !previousSkinStill_) {
                // (not moved this frame: last frame's are this frame's, no motion of their own)
                putSkin(skinVertices_, meshVertexCount_);
                previousSkinStill_ = true;
                posed = true;
            }
            if (posed) {
                memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
            }
            if (skinning) recordSkinBuild(cmd);
            recordTlasBuild(cmd);
            stamp(1 + TimerScene);
            bindSet();
            dispatch(skyPipeline_, 0, SkyViewExtent);
        }
        if (serPipeline_) {
            // The path tracer as a ray tracing pipeline (SER): what came before visible to it, what it wrote to what
            // follows.
            fullBarrier(cmd);
            // (the last: the reordering, where the shader is built with it: 0 none, 1 once after the first bounce, 2 every bounce)
            uint32_t push[4] = {0, view.renderExtent.width, view.renderExtent.height, 2u};
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, serPipeline_);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipelineLayout_, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(cmd, pipelineLayout_, shaderStages_, 0, sizeof(push), push);
            const VkStridedDeviceAddressRegionKHR none{};
            vkCmdTraceRaysKHR(cmd, &serRaygen_, &none, &none, &none, view.renderExtent.width, view.renderExtent.height, 1);
            fullBarrier(cmd);
        } else {
            dispatch(pathTracePipeline_, 0);
        }
        stamp(1 + TimerPathTrace);
        if (constants.flags[0] == 1) { // SVGF
            dispatch(temporalPipeline_, 0);
            stamp(1 + TimerTemporal);
            for (uint32_t i = 0; i < AtrousIterations; ++i) dispatch(atrousPipeline_, i);
            stamp(1 + TimerAtrous);
        } else {
            stamp(1 + TimerTemporal);
            stamp(1 + TimerAtrous);
        }
        dispatch(compositePipeline_, 0);
        stamp(1 + TimerComposite);

        if (view.dlssActive) {
            bool evaluated =
                streamline_->rayReconstructionActive()
                    ? streamline_->evaluateRayReconstruction(
                          v, cmd, slImage(view.color), slImage(view.scaled), slImage(view.depth), slImage(view.motion),
                          {slImage(view.diffuseAlbedo), slImage(view.specularAlbedo), slImage(view.normalRoughness),
                           slImage(view.specularHitDistance)})
                    : streamline_->evaluateDlss(v, cmd, slImage(view.color), slImage(view.scaled), slImage(view.depth),
                                                slImage(view.motion));
            if (evaluated) bindSet(); // DLSS leaves its own pipeline and descriptors bound
            memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        }
        stamp(1 + TimerUpscale);
        if (v == 0) {
            // UI layer (cleared when there is no UI), then the encode pass composites it.
            memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
            if (recordUi) {
                recordUi(cmd, ui_.view, displayExtent_);
            } else {
                VkClearColorValue clear{};
                VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdClearColorImage(cmd, ui_.image, VK_IMAGE_LAYOUT_GENERAL, &clear, 1, &range);
            }
            memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
            bindSet(); // the UI pipeline left its own state bound
        }
        if (v == 0) {
            dispatch(meterPipeline_, 0, VkExtent2D{8, 8}); // one workgroup
            memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferCopy region{0, 0, meterBuffer_.size};
            vkCmdCopyBuffer(cmd, meterBuffer_.buffer, frame.meterReadback.buffer, 1, &region);
            frame.meterReadbackPending = true;
        }
        const bool glow = constants.glare[0] > 0.0f && constants.glare[2] > 0.0f, star = constants.streak[0] > 0.0f;
        if (glow || star) {
            // The bright part; the star's lines from it; then the glow, which blurs it level by level.
            const VkExtent2D quarter{(view.outputExtent.width + 3) / 4, (view.outputExtent.height + 3) / 4};
            dispatch(glareDownPipeline_, 0, quarter);
            const uint32_t lines = star ? std::max(uint32_t(constants.streak[2]) / 2u, 1u) : 0u;
            for (uint32_t i = 0; i < lines * 3; ++i) dispatch(glareStreakPipeline_, i, quarter);
            for (uint32_t i = 0; glow && i < uint32_t(constants.glare[2]) * 2; ++i) dispatch(glareBlurPipeline_, i, quarter);
        }
        if (v == 0 && (uint32_t(constants.classic[3] + 0.5f) & 3u) != 0) dispatch(classicPipeline_, 0, view.outputExtent);
        dispatch(encodePipeline_, 0, view.outputExtent);
        stamp(1 + TimerUi);
    }
    if (overFrame_) overFrame_(cmd);
    timestamp(QueriesPerFrame - 1);
    queryWritten_[frameSlot] = true;

    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    auto fullBlit = [](VkExtent2D src, VkOffset3D dstMin, VkOffset3D dstMax) {
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {int32_t(src.width), int32_t(src.height), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[0] = dstMin;
        blit.dstOffsets[1] = dstMax;
        return blit;
    };

    if (streamline_->frameGenEnabled()) {
        // Frame generation interpolates the scene (HUD-less copy in the backbuffer format)
        // and redraws the UI layer on top, so it can keep running while the menu is open.
        VkImageBlit copy = fullBlit(displayExtent_, {0, 0, 0},
                                    {int32_t(displayExtent_.width), int32_t(displayExtent_.height), 1});
        vkCmdBlitImage(cmd, hudlessEncoded_.image, VK_IMAGE_LAYOUT_GENERAL, hudless_.image, VK_IMAGE_LAYOUT_GENERAL, 1,
                       &copy, VK_FILTER_NEAREST);
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
        Streamline::Image hudless{hudless_.image, hudless_.view, hudless_.format, displayExtent_.width,
                                  displayExtent_.height,
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                      VK_IMAGE_USAGE_SAMPLED_BIT};
        Streamline::Image uiLayer{ui_.image, ui_.view, ui_.format, displayExtent_.width, displayExtent_.height, UiUsage};
        streamline_->tagFrameGen(cmd, slImage(views_[0].depth), slImage(views_[0].motion), hudless, uiLayer);
    }

    // The window: the view, fitted.
    if (presenting_) {
        imageBarrier(cmd, swapchainImage, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_NONE,
                     VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkExtent2D window = gpu_->vkbSwapchain.extent;
        VkExtent2D source = views_[0].outputExtent;
        VkImageBlit blit = fullBlit(source, {0, 0, 0}, {int32_t(window.width), int32_t(window.height), 1});
        vkCmdBlitImage(cmd, views_[0].output.image, VK_IMAGE_LAYOUT_GENERAL, swapchainImage,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        imageBarrier(cmd, swapchainImage, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    } else if (presents) {
        // (presented as it is: only made presentable)
        imageBarrier(cmd, swapchainImage, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_NONE,
                     VK_ACCESS_2_NONE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    VK_CHECK(vkEndCommandBuffer(cmd));

    VkSemaphore renderFinished = presents ? renderFinished_[imageIndex] : VK_NULL_HANDLE;
    VkSemaphoreSubmitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    waitInfo.semaphore = frame.imageAcquired;
    waitInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    VkSemaphoreSubmitInfo signalInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signalInfo.semaphore = renderFinished;
    signalInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    // Pending scene updates (BLAS/TLAS builds, uploads) run first, in the same submission.
    VkCommandBufferSubmitInfo cmdInfos[2]{};
    uint32_t cmdCount = 0;
    if (sceneRecording_) {
        VkCommandBuffer sceneCmd = frames_[sceneSlot_].sceneCmd;
        fullBarrier(sceneCmd);
        VK_CHECK(vkEndCommandBuffer(sceneCmd));
        cmdInfos[cmdCount++] = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, sceneCmd};
        sceneRecording_ = false;
    }
    cmdInfos[cmdCount++] = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd};
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.waitSemaphoreInfoCount = presents ? 1 : 0;
    submit.pWaitSemaphoreInfos = &waitInfo;
    submit.commandBufferInfoCount = cmdCount;
    submit.pCommandBufferInfos = cmdInfos;
    submit.signalSemaphoreInfoCount = presents ? 1 : 0;
    submit.pSignalSemaphoreInfos = &signalInfo;
    streamline_->markRenderSubmit(true);
    VK_CHECK(vkQueueSubmit2(gpu_->queue, 1, &submit, frame.inFlight));
    streamline_->markRenderSubmit(false);
    if (!presents) {
        ++frameCounter_;
        return true;
    }

    VkPresentInfoKHR presentInfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &renderFinished;
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = &gpu_->vkbSwapchain.swapchain;
    presentInfo.pImageIndices = &imageIndex;
    streamline_->markPresent(true);
    const auto presentStart = std::chrono::steady_clock::now();
    VkResult present = vkQueuePresentKHR(gpu_->queue, &presentInfo);
    waitMs_ += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - presentStart).count();
    streamline_->markPresent(false);
    ++frameCounter_;
    if (present == VK_ERROR_OUT_OF_DATE_KHR || present == VK_SUBOPTIMAL_KHR) return false;
    VK_CHECK(present);
    return true;
}

// ---------------------------------------------------------------- the game's frames, EP1ReTraced showing them

bool Renderer::createHostPass(const std::string& shaderDir) {
    const VkDevice device = gpu_->device;
    VkDescriptorSetLayoutBinding bindings[6]{};
    for (uint32_t i = 0; i < 6; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = 6;
    layoutInfo.pBindings = bindings;
    VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &hostSetLayout_));
    VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &hostSetLayout_;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &push;
    VK_CHECK(vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &hostPipelineLayout_));
    std::vector<uint32_t> code = readSpirv(shaderDir + "hostframe.spv");
    if (code.empty()) {
        std::fprintf(stderr, "Failed to read shader %shostframe.spv\n", shaderDir.c_str());
        return false;
    }
    VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    moduleInfo.codeSize = code.size() * sizeof(uint32_t);
    moduleInfo.pCode = code.data();
    VkShaderModule module = VK_NULL_HANDLE;
    VK_CHECK(vkCreateShaderModule(device, &moduleInfo, nullptr, &module));
    VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipelineInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipelineInfo.stage.module = module;
    pipelineInfo.stage.pName = "main";
    pipelineInfo.layout = hostPipelineLayout_;
    VK_CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &hostPipeline_));
    vkDestroyShaderModule(device, module, nullptr);
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 6};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &hostPool_));
    VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocInfo.descriptorPool = hostPool_;
    allocInfo.descriptorSetCount = 1;
    allocInfo.pSetLayouts = &hostSetLayout_;
    VK_CHECK(vkAllocateDescriptorSets(device, &allocInfo, &hostSet_));
    VkCommandPoolCreateInfo cmdPoolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cmdPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cmdPoolInfo.queueFamilyIndex = gpu_->queueFamily;
    VK_CHECK(vkCreateCommandPool(device, &cmdPoolInfo, nullptr, &hostCommandPool_));
    for (HostSlot& slot : hostSlots_) {
        VkCommandBufferAllocateInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cmdInfo.commandPool = hostCommandPool_;
        cmdInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdInfo.commandBufferCount = 1;
        VK_CHECK(vkAllocateCommandBuffers(device, &cmdInfo, &slot.cmd));
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VK_CHECK(vkCreateFence(device, &fenceInfo, nullptr, &slot.done));
        VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK_CHECK(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &slot.acquired));
    }
    return true;
}

void Renderer::destroyHostTargets() {
    for (Image* image : {&hostScene_, &hostUi_, &hostFinal_, &hostHudless_, &hostUnder_, &hostUiOut_, &hostHudOut_})
        if (image->image) gpu_->destroyImage(*image);
    hostExtent_ = {};
    hostFormat_ = VK_FORMAT_UNDEFINED;
}

bool Renderer::presentHostFrame(VkImage frame, VkImage under, VkExtent2D extent, bool hdrFrame, float paperWhite) {
    (void)hdrFrame; // (the frame's encoding is the same curve either way: hostframe.slang)
    if (!hostPipeline_ || !frame || !extent.width || !extent.height || !gpu_->vkbSwapchain.swapchain) return true;
    const VkDevice device = gpu_->device;
    HostSlot& slot = hostSlots_[hostIndex_++ % 2];
    VK_CHECK(vkWaitForFences(device, 1, &slot.done, VK_TRUE, UINT64_MAX));
    // The images at the swapchain's size (made again when it changes).
    const VkExtent2D window = gpu_->vkbSwapchain.extent;
    if (window.width != hostExtent_.width || window.height != hostExtent_.height || gpu_->vkbSwapchain.image_format != hostFormat_) {
        vkDeviceWaitIdle(device);
        destroyHostTargets();
        hostExtent_ = window;
        hostFormat_ = gpu_->vkbSwapchain.image_format;
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        hostScene_ = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, window, usage);
        hostFinal_ = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, window, usage);
        hostUi_ = gpu_->createImage(VK_FORMAT_R8G8B8A8_UNORM, window, usage | VK_IMAGE_USAGE_SAMPLED_BIT);
        hostHudless_ = gpu_->createImage(hostFormat_, window,
                                         VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        hostUnder_ = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, window, usage);
        hostUiOut_ = gpu_->createImage(VK_FORMAT_R8G8B8A8_UNORM, window, usage | VK_IMAGE_USAGE_SAMPLED_BIT);
        hostHudOut_ = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, window, usage);
        VkDescriptorImageInfo infos[6] = {{VK_NULL_HANDLE, hostScene_.view, VK_IMAGE_LAYOUT_GENERAL},
                                          {VK_NULL_HANDLE, hostUi_.view, VK_IMAGE_LAYOUT_GENERAL},
                                          {VK_NULL_HANDLE, hostFinal_.view, VK_IMAGE_LAYOUT_GENERAL},
                                          {VK_NULL_HANDLE, hostUnder_.view, VK_IMAGE_LAYOUT_GENERAL},
                                          {VK_NULL_HANDLE, hostUiOut_.view, VK_IMAGE_LAYOUT_GENERAL},
                                          {VK_NULL_HANDLE, hostHudOut_.view, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet writes[6]{};
        for (uint32_t b = 0; b < 6; ++b) {
            writes[b] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[b].dstSet = hostSet_;
            writes[b].dstBinding = b;
            writes[b].descriptorCount = 1;
            writes[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[b].pImageInfo = &infos[b];
        }
        vkUpdateDescriptorSets(device, 6, writes, 0, nullptr);
    }

    uint32_t imageIndex = 0;
    VkResult acquire = vkAcquireNextImageKHR(device, gpu_->vkbSwapchain.swapchain, UINT64_MAX, slot.acquired, VK_NULL_HANDLE,
                                             &imageIndex);
    if (acquire == VK_ERROR_OUT_OF_DATE_KHR) return false;
    if (acquire != VK_SUBOPTIMAL_KHR) VK_CHECK(acquire);
    VK_CHECK(vkResetFences(device, 1, &slot.done));
    VkCommandBuffer cmd = slot.cmd;
    VK_CHECK(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cmd, &beginInfo));

    // The game's frame from the game (its queue family), and back once read.
    auto external = [&](bool acquireIt) {
        VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.srcStageMask = acquireIt ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_BLIT_BIT;
        barrier.srcAccessMask = acquireIt ? VK_ACCESS_2_NONE : VK_ACCESS_2_TRANSFER_READ_BIT;
        barrier.dstStageMask = acquireIt ? VK_PIPELINE_STAGE_2_BLIT_BIT : VK_PIPELINE_STAGE_2_NONE;
        barrier.dstAccessMask = acquireIt ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_NONE;
        barrier.oldLayout = barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = acquireIt ? VK_QUEUE_FAMILY_EXTERNAL : gpu_->queueFamily;
        barrier.dstQueueFamilyIndex = acquireIt ? gpu_->queueFamily : VK_QUEUE_FAMILY_EXTERNAL;
        barrier.image = frame;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(cmd, &dependency);
    };
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
                  VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    external(true);
    // Fitted into the window, its shape kept (black round it), the UI layer the same way.
    const float scale = std::min(float(window.width) / float(extent.width), float(window.height) / float(extent.height));
    const int32_t w = int32_t(float(extent.width) * scale + 0.5f), h = int32_t(float(extent.height) * scale + 0.5f);
    const int32_t x = (int32_t(window.width) - w) / 2, y = (int32_t(window.height) - h) / 2;
    VkClearColorValue black{};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (w != int32_t(window.width) || h != int32_t(window.height)) {
        vkCmdClearColorImage(cmd, hostScene_.image, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &range);
        vkCmdClearColorImage(cmd, hostUi_.image, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &range);
        vkCmdClearColorImage(cmd, hostUnder_.image, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &range);
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                      VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    auto fit = [&](VkExtent2D source) {
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {int32_t(source.width), int32_t(source.height), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[0] = {x, y, 0};
        blit.dstOffsets[1] = {x + w, y + h, 1};
        return blit;
    };
    VkImageBlit frameBlit = fit(extent);
    vkCmdBlitImage(cmd, frame, VK_IMAGE_LAYOUT_GENERAL, hostScene_.image, VK_IMAGE_LAYOUT_GENERAL, 1, &frameBlit, VK_FILTER_LINEAR);
    VkImageBlit uiBlit = fit(ui_.extent);
    vkCmdBlitImage(cmd, ui_.image, VK_IMAGE_LAYOUT_GENERAL, hostUi_.image, VK_IMAGE_LAYOUT_GENERAL, 1, &uiBlit, VK_FILTER_LINEAR);
    // Frame generation: EP1ReTraced's picture under the frame, fitted the same way (the same texels where
    // the game drew nothing).
    const bool withUnder = under && streamline_->frameGenEnabled();
    if (withUnder)
        vkCmdBlitImage(cmd, under, VK_IMAGE_LAYOUT_GENERAL, hostUnder_.image, VK_IMAGE_LAYOUT_GENERAL, 1, &frameBlit, VK_FILTER_LINEAR);
    external(false);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    // Into the swapchain's encoding, the UI over it.
    struct {
        uint32_t width, height, outputHdr;
        float paperWhite;
        uint32_t under, pad[3];
    } push{window.width, window.height, gpu_->hdrActive ? 1u : 0u, paperWhite, withUnder ? 1u : 0u, {}};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hostPipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hostPipelineLayout_, 0, 1, &hostSet_, 0, nullptr);
    vkCmdPushConstants(cmd, hostPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, (window.width + 7) / 8, (window.height + 7) / 8, 1);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                  VK_ACCESS_2_TRANSFER_READ_BIT);
    VkImageBlit whole{};
    whole.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    whole.srcOffsets[1] = {int32_t(window.width), int32_t(window.height), 1};
    whole.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    whole.dstOffsets[1] = {int32_t(window.width), int32_t(window.height), 1};
    if (streamline_->frameGenEnabled()) {
        // Frame generation: the scene in the backbuffer's format without the UI, the UI layer, and the
        // frame's own depth and motion (its picture's, drawn just before).
        vkCmdBlitImage(cmd, hostHudOut_.image, VK_IMAGE_LAYOUT_GENERAL, hostHudless_.image, VK_IMAGE_LAYOUT_GENERAL, 1, &whole,
                       VK_FILTER_NEAREST);
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                      VK_ACCESS_2_MEMORY_READ_BIT);
        Streamline::Image hudless{hostHudless_.image, hostHudless_.view, hostHudless_.format, window.width, window.height,
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
        Streamline::Image uiLayer{hostUiOut_.image, hostUiOut_.view, hostUiOut_.format, window.width, window.height,
                                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                      VK_IMAGE_USAGE_SAMPLED_BIT};
        streamline_->tagFrameGen(cmd, slImage(views_[0].depth), slImage(views_[0].motion), hudless, uiLayer);
    }
    const VkImage swapchainImage = gpu_->swapchainImages[imageIndex];
    imageBarrier(cmd, swapchainImage, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdBlitImage(cmd, hostFinal_.image, VK_IMAGE_LAYOUT_GENERAL, swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole,
                   VK_FILTER_NEAREST);
    imageBarrier(cmd, swapchainImage, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE,
                 VK_ACCESS_2_NONE, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    VK_CHECK(vkEndCommandBuffer(cmd));

    VkSemaphore renderFinished = renderFinished_[imageIndex];
    VkSemaphoreSubmitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    waitInfo.semaphore = slot.acquired;
    waitInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    VkSemaphoreSubmitInfo signalInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signalInfo.semaphore = renderFinished;
    signalInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd};
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.waitSemaphoreInfoCount = 1;
    submit.pWaitSemaphoreInfos = &waitInfo;
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &cmdInfo;
    submit.signalSemaphoreInfoCount = 1;
    submit.pSignalSemaphoreInfos = &signalInfo;
    VK_CHECK(vkQueueSubmit2(gpu_->queue, 1, &submit, slot.done));

    VkPresentInfoKHR presentInfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &renderFinished;
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = &gpu_->vkbSwapchain.swapchain;
    presentInfo.pImageIndices = &imageIndex;
    streamline_->markPresent(true);
    VkResult present = vkQueuePresentKHR(gpu_->queue, &presentInfo);
    streamline_->markPresent(false);
    if (present == VK_ERROR_OUT_OF_DATE_KHR || present == VK_SUBOPTIMAL_KHR) return false;
    VK_CHECK(present);
    return true;
}
