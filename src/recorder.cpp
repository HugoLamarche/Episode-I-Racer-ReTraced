#include "recorder.h"

#include <SDL3/SDL.h>

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <fstream>

namespace {

struct RecordPush {
    uint32_t width, height, codedWidth, codedHeight, mode;
    float paperWhite;
    uint32_t chroma444, pad;
};

VkShaderModule loadModule(VkDevice device, const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return VK_NULL_HANDLE;
    const size_t size = size_t(file.tellg());
    std::vector<uint32_t> code((size + 3) / 4);
    file.seekg(0);
    file.read(reinterpret_cast<char*>(code.data()), std::streamsize(size));
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = size;
    info.pCode = code.data();
    VkShaderModule module = VK_NULL_HANDLE;
    vkCreateShaderModule(device, &info, nullptr, &module);
    return module;
}

Mp4Writer::Codec fileCodec(VideoCodec codec) {
    return codec == VideoCodec::H264 ? Mp4Writer::Codec::H264 : codec == VideoCodec::H265 ? Mp4Writer::Codec::H265 : Mp4Writer::Codec::AV1;
}

} // namespace

bool Recorder::init(Gpu& gpu, const std::string& shaderDir, uint32_t encoder) {
    encodeQueue_ = encoder;
    gpu_ = &gpu;
    const VkDevice device = gpu.device;
    VkDescriptorSetLayoutBinding bindings[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = 3;
    layoutInfo.pBindings = bindings;
    VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &setLayout_));
    VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(RecordPush)};
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &setLayout_;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &push;
    VK_CHECK(vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout_));
    auto pipeline = [&](const char* name, VkPipeline& out) {
        VkShaderModule module = loadModule(device, shaderDir + "/" + name + ".spv");
        if (!module) {
            std::printf("Recording: shader %s missing\n", name);
            return false;
        }
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = module;
        info.stage.pName = "main";
        info.layout = pipelineLayout_;
        const bool ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &out) == VK_SUCCESS;
        vkDestroyShaderModule(device, module, nullptr);
        return ok;
    };
    if (!pipeline("recordYuv8", pipeline8_) || !pipeline("recordYuv10", pipeline10_)) return false;
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * VideoEncoder::Slots};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = VideoEncoder::Slots;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &descriptorPool_));
    VkCommandPoolCreateInfo cmdPoolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cmdPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cmdPoolInfo.queueFamilyIndex = gpu.queueFamily;
    VK_CHECK(vkCreateCommandPool(device, &cmdPoolInfo, nullptr, &pool_));
    VkCommandBufferAllocateInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cmdInfo.commandPool = pool_;
    cmdInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdInfo.commandBufferCount = VideoEncoder::Slots;
    VK_CHECK(vkAllocateCommandBuffers(device, &cmdInfo, cmds_));
    return true;
}

void Recorder::shutdown() {
    if (!gpu_) return;
    stop();
    const VkDevice device = gpu_->device;
    vkDeviceWaitIdle(device);
    if (pool_) vkDestroyCommandPool(device, pool_, nullptr);
    if (descriptorPool_) vkDestroyDescriptorPool(device, descriptorPool_, nullptr);
    if (pipeline8_) vkDestroyPipeline(device, pipeline8_, nullptr);
    if (pipeline10_) vkDestroyPipeline(device, pipeline10_, nullptr);
    if (pipelineLayout_) vkDestroyPipelineLayout(device, pipelineLayout_, nullptr);
    if (setLayout_) vkDestroyDescriptorSetLayout(device, setLayout_, nullptr);
    pool_ = VK_NULL_HANDLE;
    descriptorPool_ = VK_NULL_HANDLE;
    pipeline8_ = pipeline10_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    setLayout_ = VK_NULL_HANDLE;
    gpu_ = nullptr;
}

std::filesystem::path Recorder::folder() {
    const char* videos = SDL_GetUserFolder(SDL_FOLDER_VIDEOS);
    std::filesystem::path base = videos ? std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(videos)))
                                        : std::filesystem::current_path();
    return base / "EP1ReTraced";
}

bool Recorder::start(const Settings& settings, const Source& source, uint32_t gameProcess, const std::filesystem::path& path) {
    stop();
    if (!gpu_ || !pipeline8_ || source.extent.width == 0 || source.extent.height == 0) {
        message_ = "Could not record: nothing to record yet";
        return false;
    }
    settings_ = settings;
    mode_ = source.mode;
    hdr_ = source.mode != 0;
    // The recording's size: the output's, or the height asked for in the output's shape (even; AV1
    // in eights, so that players need not crop).
    uint32_t w = source.extent.width, h = source.extent.height;
    if (settings.height > 0) {
        h = uint32_t(settings.height);
        w = uint32_t(std::lround(double(h) * source.extent.width / source.extent.height));
    }
    const VkExtent2D step = VideoEncoder::sizeAlignment(*gpu_, settings.codec, hdr_);
    w = std::max(w / step.width * step.width, 64u);
    h = std::max(h / step.height * step.height, 64u);
    size_ = {w, h};

    VideoEncoder::Config config;
    config.codec = settings.codec;
    config.width = w;
    config.height = h;
    config.hdr = hdr_;
    config.chroma444 = settings.chroma444;
    config.fps = std::max(settings.fps, 1u);
    config.rate = settings.rate;
    config.bitrate = uint64_t(std::max(settings.bitrateMbps, 0.5f) * 1e6);
    config.maxBitrate = uint64_t(std::max(settings.maxBitrateMbps, settings.bitrateMbps) * 1e6);
    config.qp = settings.qp;
    config.bufferMs = settings.bufferMs;
    config.gopFrames = std::max(1u, uint32_t(std::lround(settings.keyFrameSeconds * config.fps)));
    config.qualityLevel = settings.qualityLevel;
    config.queue = encodeQueue_;
    config.tuning = settings.tuning;
    std::string error;
    if (!encoder_.init(*gpu_, config, error)) {
        message_ = "Could not record: " + error;
        std::printf("Recording: %s\n", message_.c_str());
        encoder_.shutdown();
        return false;
    }
    scaled_ = gpu_->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, size_, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
    // Each slot's conversion: the frame into its planes.
    VK_CHECK(vkResetDescriptorPool(gpu_->device, descriptorPool_, 0));
    for (uint32_t i = 0; i < VideoEncoder::Slots; ++i) {
        VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocInfo.descriptorPool = descriptorPool_;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &setLayout_;
        VK_CHECK(vkAllocateDescriptorSets(gpu_->device, &allocInfo, &sets_[i]));
        VkDescriptorImageInfo images[3] = {{VK_NULL_HANDLE, scaled_.view, VK_IMAGE_LAYOUT_GENERAL},
                                           {VK_NULL_HANDLE, encoder_.luma(int(i)).view, VK_IMAGE_LAYOUT_GENERAL},
                                           {VK_NULL_HANDLE, encoder_.chroma(int(i)).view, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet writes[3]{};
        for (uint32_t b = 0; b < 3; ++b) {
            writes[b] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[b].dstSet = sets_[i];
            writes[b].dstBinding = b;
            writes[b].descriptorCount = 1;
            writes[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[b].pImageInfo = &images[b];
        }
        vkUpdateDescriptorSets(gpu_->device, 3, writes, 0, nullptr);
    }

    // The file: Videos\EP1ReTraced\EP1ReTraced_<date>_<time>.mp4.
    std::error_code ignored;
    std::filesystem::create_directories(folder(), ignored);
    char name[64];
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    std::strftime(name, sizeof(name), "EP1ReTraced_%Y%m%d_%H%M%S", &local);
    const std::filesystem::path stem = path.empty() ? folder() / name : path.parent_path() / path.stem();
    path_ = stem;
    path_ += ".mp4";
    for (int n = 2; std::filesystem::exists(path_) && n < 1000; ++n) {
        path_ = stem;
        path_ += "_" + std::to_string(n) + ".mp4";
    }

    // The game's sound, from now.
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    startQpc_ = qpc.QuadPart;
    message_.clear();
    bool withAudio = false;
    if (gameProcess && settings.gameAudio) {
        audio_.start(gameProcess, settings.audioBitrate, startQpc_); // (not waited for: see poll())
        withAudio = true;
    }
    Mp4Writer::Video video;
    video.codec = fileCodec(settings.codec);
    video.width = w;
    video.height = h;
    video.headers = encoder_.headers();
    video.hdr = hdr_;
    video.chroma444 = settings.chroma444;
    video.bitDepth = hdr_ ? 10 : 8;
    video.peakNits = source.peakNits;
    video.averageNits = source.paperWhite;
    video.fps = config.fps;
    Mp4Writer::Audio audio;
    audio.sampleRate = AudioCapture::SampleRate;
    audio.channels = AudioCapture::Channels;
    audio.bitrate = settings.audioBitrate;
    audio.config = AudioCapture::config();
    if (!writer_.open(path_, video, withAudio ? &audio : nullptr)) {
        message_ = "Could not record: the file could not be made (" + path_.string() + ")";
        audio_.stop();
        encoder_.shutdown();
        gpu_->destroyImage(scaled_);
        return false;
    }
    recording_ = true;
    firstUs_ = -1;
    nextUs_ = lastUs_ = 0;
    frameIndex_ = framesEncoded_ = framesDropped_ = 0;
    std::printf("Recording: %s\n", path_.string().c_str());
    return true;
}

void Recorder::stop() {
    if (!recording_) return;
    recording_ = false;
    encoder_.collect(packets_, true);
    audio_.stop();
    writePackets();
    const double length = writer_.seconds();
    const bool ok = writer_.close();
    encoder_.shutdown();
    vkQueueWaitIdle(gpu_->queue);
    gpu_->destroyImage(scaled_);
    char text[64];
    std::snprintf(text, sizeof(text), "%.1f s", length);
    if (ok) message_ = "Saved " + path_.filename().string() + " (" + text + ")" + (message_.empty() ? "" : "; " + message_);
    else message_ = "The recording could not be written whole (the disk full?): " + path_.string() + " (" + text + " recorded)";
    std::printf("Recording: %s\n", message_.c_str());
}

double Recorder::seconds() const { return writer_.seconds(); }

void Recorder::poll() {
    if (!recording_) return;
    // (the sound's capture failed to start: said, the recording goes on without it)
    if (audio_.failed() && message_.empty()) {
        message_ = "No sound: " + audio_.lastError();
        std::printf("Recording: %s\n", message_.c_str());
    }
    encoder_.collect(packets_, false);
    writePackets();
    // (a write failed, the disk full: stopped now, said; what was written up to then stays playable)
    if (writer_.failed()) stop();
}

void Recorder::writePackets() {
    for (VideoEncoder::Packet& packet : packets_) writer_.writeVideo(packet.data, packet.time, packet.key);
    packets_.clear();
    audio_.take(audioFrames_);
    for (const std::vector<uint8_t>& frame : audioFrames_) writer_.writeAudio(frame.data(), frame.size());
    audioFrames_.clear();
}

void Recorder::frame(const Source& source, int64_t timeUs) {
    if (!recording_ || !source.image || source.extent.width == 0) return;
    if (source.mode != mode_) {
        // (an SDR recording cannot take HDR frames, nor the other way)
        stop();
        message_ = std::string("Recording stopped: the output switched to ") + (source.mode ? "HDR" : "SDR") + " (" + message_ + ")";
        return;
    }
    if (firstUs_ < 0) firstUs_ = timeUs;
    const int64_t t = timeUs - firstUs_;
    const int64_t period = 1000000 / int64_t(std::max(settings_.fps, 1u));
    if (settings_.variableRate) {
        // Each frame at its own time, at most fps of them a second (on average: the next one allowed a
        // period after the last allowed time, not after the frame, which may have come late).
        if (frameIndex_ > 0 && t < nextUs_) return;
        encodeOne(source, t);
        nextUs_ = std::max(nextUs_ + period, t - period / 2);
        lastUs_ = t;
    } else {
        // Exactly fps a second: the frames due by now (this one, repeated when frames come slower).
        int due = 0;
        while (nextUs_ <= t && due < 4) {
            // (a repeat never waits for the encoder, which would slow the frames down further and ask for
            // more repeats: left out, the frame before it stays shown as long)
            if (due == 0 || encoder_.slotFree(packets_)) encodeOne(source, nextUs_);
            else ++framesDropped_;
            nextUs_ += period;
            ++due;
        }
        if (nextUs_ <= t) {
            // Far behind (a hitch): the rest left out.
            const int64_t missed = (t - nextUs_) / period + 1;
            framesDropped_ += uint64_t(missed);
            nextUs_ += missed * period;
        }
    }
    poll();
}

void Recorder::encodeOne(const Source& source, int64_t timeUs) {
    const int slot = encoder_.beginFrame(packets_);
    VkCommandBuffer cmd = cmds_[slot];
    VK_CHECK(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cmd, &beginInfo));
    // The source once written (earlier on this queue, or by the game), the scaled image once read.
    auto external = [&](bool acquire) {
        VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.srcStageMask = acquire ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_BLIT_BIT;
        barrier.srcAccessMask = acquire ? VK_ACCESS_2_NONE : VK_ACCESS_2_TRANSFER_READ_BIT;
        barrier.dstStageMask = acquire ? VK_PIPELINE_STAGE_2_BLIT_BIT : VK_PIPELINE_STAGE_2_NONE;
        barrier.dstAccessMask = acquire ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_NONE;
        barrier.oldLayout = barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_EXTERNAL : gpu_->queueFamily;
        barrier.dstQueueFamilyIndex = acquire ? gpu_->queueFamily : VK_QUEUE_FAMILY_EXTERNAL;
        barrier.image = source.image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(cmd, &dependency);
    };
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_BLIT_BIT,
                  VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (source.external) external(true);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {int32_t(source.extent.width), int32_t(source.extent.height), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {int32_t(size_.width), int32_t(size_.height), 1};
    vkCmdBlitImage(cmd, source.image, VK_IMAGE_LAYOUT_GENERAL, scaled_.image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
    if (source.external) external(false);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    // Into Y'CbCr, the slot's planes.
    const VkExtent2D coded = encoder_.codedExtent();
    RecordPush push{size_.width, size_.height, coded.width, coded.height, uint32_t(mode_), source.paperWhite,
                    settings_.chroma444 ? 1u : 0u, 0u};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hdr_ ? pipeline10_ : pipeline8_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &sets_[slot], 0, nullptr);
    vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, (coded.width / 2 + 7) / 8, (coded.height / 2 + 7) / 8, 1);
    VK_CHECK(vkEndCommandBuffer(cmd));
    VkCommandBufferSubmitInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cmdInfo.commandBuffer = cmd;
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = encoder_.ready(slot);
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &cmdInfo;
    submit.signalSemaphoreInfoCount = 1;
    submit.pSignalSemaphoreInfos = &signal;
    VK_CHECK(vkQueueSubmit2(gpu_->queue, 1, &submit, VK_NULL_HANDLE));
    encoder_.encode(slot, timeUs);
    ++frameIndex_;
    ++framesEncoded_;
}
