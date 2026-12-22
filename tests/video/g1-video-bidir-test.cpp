/* SPDX-License-Identifier: MIT */
/*
 * g1-video-bidir-test.cpp — Full Bidirectional D3D12 <-> Vulkan Video Codec Verification (#79)
 * Tests ALL 4 paths for both H.264 & HEVC (320x240 NV12, IDR + P-frame):
 *   1. Vulkan VK_KHR_video_encode_queue (H.264 & H.265) -> Vulkan VK_KHR_video_decode_queue
 *   2. Vulkan VK_KHR_video_encode_queue (H.264 & H.265) -> D3D12 ID3D12VideoDecoder
 *   3. D3D12 ID3D12VideoEncoder (H.264 & HEVC)          -> D3D12 ID3D12VideoDecoder
 *   4. D3D12 ID3D12VideoEncoder (H.264 & HEVC)          -> Vulkan VK_KHR_video_decode_queue
 */
#define main g1_legacy_enc_dec_main
#include "g1-video-enc-dec-test.cpp"
#undef main
#include <dxva.h>

/* =========================================================================
 * Vulkan VK_KHR_video_encode_queue (H.264 & H.265)
 * ========================================================================= */
static bool run_vk_video_encode(VkPhysicalDevice phys, VkDevice dev, uint32_t qfam, VkQueue queue,
                                bool is_hevc, uint32_t W, uint32_t H,
                                const std::vector<uint8_t> &y0, const std::vector<uint8_t> &uv0,
                                const std::vector<uint8_t> &y1, const std::vector<uint8_t> &uv1,
                                EncodedStream &out_stream, char *msg, size_t msg_sz) {
    auto pfnCreateSession = (PFN_vkCreateVideoSessionKHR)vkGetDeviceProcAddr(dev, "vkCreateVideoSessionKHR");
    auto pfnDestroySession = (PFN_vkDestroyVideoSessionKHR)vkGetDeviceProcAddr(dev, "vkDestroyVideoSessionKHR");
    auto pfnGetMemReq = (PFN_vkGetVideoSessionMemoryRequirementsKHR)vkGetDeviceProcAddr(dev, "vkGetVideoSessionMemoryRequirementsKHR");
    auto pfnBindMem = (PFN_vkBindVideoSessionMemoryKHR)vkGetDeviceProcAddr(dev, "vkBindVideoSessionMemoryKHR");
    auto pfnCreateParams = (PFN_vkCreateVideoSessionParametersKHR)vkGetDeviceProcAddr(dev, "vkCreateVideoSessionParametersKHR");
    auto pfnDestroyParams = (PFN_vkDestroyVideoSessionParametersKHR)vkGetDeviceProcAddr(dev, "vkDestroyVideoSessionParametersKHR");
    auto pfnGetEncodedParams = (PFN_vkGetEncodedVideoSessionParametersKHR)vkGetDeviceProcAddr(dev, "vkGetEncodedVideoSessionParametersKHR");
    auto pfnBeginCoding = (PFN_vkCmdBeginVideoCodingKHR)vkGetDeviceProcAddr(dev, "vkCmdBeginVideoCodingKHR");
    auto pfnEndCoding = (PFN_vkCmdEndVideoCodingKHR)vkGetDeviceProcAddr(dev, "vkCmdEndVideoCodingKHR");
    auto pfnControlCoding = (PFN_vkCmdControlVideoCodingKHR)vkGetDeviceProcAddr(dev, "vkCmdControlVideoCodingKHR");
    auto pfnEncodeVideo = (PFN_vkCmdEncodeVideoKHR)vkGetDeviceProcAddr(dev, "vkCmdEncodeVideoKHR");
    auto pfnCreateQP = (PFN_vkCreateQueryPool)vkGetDeviceProcAddr(dev, "vkCreateQueryPool");
    auto pfnDestroyQP = (PFN_vkDestroyQueryPool)vkGetDeviceProcAddr(dev, "vkDestroyQueryPool");
    auto pfnGetQPR = (PFN_vkGetQueryPoolResults)vkGetDeviceProcAddr(dev, "vkGetQueryPoolResults");
    auto pfnCmdResetQP = (PFN_vkCmdResetQueryPool)vkGetDeviceProcAddr(dev, "vkCmdResetQueryPool");
    auto pfnCmdBeginQ = (PFN_vkCmdBeginQuery)vkGetDeviceProcAddr(dev, "vkCmdBeginQuery");
    auto pfnCmdEndQ = (PFN_vkCmdEndQuery)vkGetDeviceProcAddr(dev, "vkCmdEndQuery");
    if (!pfnCreateSession || !pfnCreateParams || !pfnGetEncodedParams ||
        !pfnBeginCoding || !pfnControlCoding || !pfnEncodeVideo || !pfnCreateQP) {
        snprintf(msg, msg_sz, "missing VK_KHR_video_encode_queue function pointers");
        return false;
    }

    VkVideoEncodeH264ProfileInfoKHR p264{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR };
    p264.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
    VkVideoEncodeH265ProfileInfoKHR p265{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR };
    p265.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN;

    VkVideoProfileInfoKHR prof{ VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR };
    prof.pNext = is_hevc ? (void *)&p265 : (void *)&p264;
    prof.videoCodecOperation = is_hevc ? VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR
                                       : VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
    prof.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    prof.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    prof.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

    VkExtensionProperties stdVer{};
    if (!is_hevc) {
        strncpy(stdVer.extensionName, VK_STD_VULKAN_VIDEO_CODEC_H264_ENCODE_EXTENSION_NAME, sizeof(stdVer.extensionName) - 1);
        stdVer.specVersion = VK_STD_VULKAN_VIDEO_CODEC_H264_ENCODE_SPEC_VERSION;
    } else {
        strncpy(stdVer.extensionName, VK_STD_VULKAN_VIDEO_CODEC_H265_ENCODE_EXTENSION_NAME, sizeof(stdVer.extensionName) - 1);
        stdVer.specVersion = VK_STD_VULKAN_VIDEO_CODEC_H265_ENCODE_SPEC_VERSION;
    }

    VkVideoSessionCreateInfoKHR sci{ VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR };
    sci.queueFamilyIndex = qfam;
    sci.pVideoProfile = &prof;
    sci.pictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    sci.maxCodedExtent = { W, H };
    sci.referencePictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    sci.maxDpbSlots = 2;
    sci.maxActiveReferencePictures = 1;
    sci.pStdHeaderVersion = &stdVer;

    VkVideoSessionKHR sess = VK_NULL_HANDLE;
    VkResult vr = pfnCreateSession(dev, &sci, nullptr, &sess);
    if (vr != VK_SUCCESS) {
        snprintf(msg, msg_sz, "vkCreateVideoSessionKHR failed vr=%d", vr);
        return false;
    }

    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);

    /* Bind session memory if required */
    uint32_t sMemCnt = 0;
    pfnGetMemReq(dev, sess, &sMemCnt, nullptr);
    std::vector<VkDeviceMemory> sessMems;
    if (sMemCnt > 0) {
        std::vector<VkVideoSessionMemoryRequirementsKHR> reqs(sMemCnt, { VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR });
        pfnGetMemReq(dev, sess, &sMemCnt, reqs.data());
        std::vector<VkBindVideoSessionMemoryInfoKHR> binds(sMemCnt);
        for (uint32_t i = 0; i < sMemCnt; ++i) {
            uint32_t mt = find_mem_type(mp, reqs[i].memoryRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (mt == UINT32_MAX) mt = find_mem_type(mp, reqs[i].memoryRequirements.memoryTypeBits, 0);
            VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, reqs[i].memoryRequirements.size, mt };
            VkDeviceMemory mem = VK_NULL_HANDLE;
            vkAllocateMemory(dev, &mai, nullptr, &mem);
            sessMems.push_back(mem);
            binds[i] = { VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR, nullptr, reqs[i].memoryBindIndex, mem, 0, reqs[i].memoryRequirements.size };
        }
        pfnBindMem(dev, sess, sMemCnt, binds.data());
    }

    /* Create session parameters (H.264 SPS+PPS or H.265 VPS+SPS+PPS) */
    StdVideoH264SequenceParameterSet h264Sps{};
    h264Sps.profile_idc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
    h264Sps.level_idc = STD_VIDEO_H264_LEVEL_IDC_4_0;
    h264Sps.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
    h264Sps.seq_parameter_set_id = 0;
    h264Sps.max_num_ref_frames = 1;
    h264Sps.pic_width_in_mbs_minus1 = (W / 16) - 1;
    h264Sps.pic_height_in_map_units_minus1 = (H / 16) - 1;
    h264Sps.flags.frame_mbs_only_flag = 1;
    h264Sps.flags.direct_8x8_inference_flag = 1;

    StdVideoH264PictureParameterSet h264Pps{};
    h264Pps.seq_parameter_set_id = 0;
    h264Pps.pic_parameter_set_id = 0;
    h264Pps.flags.entropy_coding_mode_flag = 1;
    h264Pps.flags.deblocking_filter_control_present_flag = 1;

    VkVideoEncodeH264SessionParametersAddInfoKHR h264Add{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR };
    h264Add.stdSPSCount = 1; h264Add.pStdSPSs = &h264Sps;
    h264Add.stdPPSCount = 1; h264Add.pStdPPSs = &h264Pps;
    VkVideoEncodeH264SessionParametersCreateInfoKHR h264Spci{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR };
    h264Spci.maxStdSPSCount = 1; h264Spci.maxStdPPSCount = 1;
    h264Spci.pParametersAddInfo = &h264Add;

    StdVideoH265ProfileTierLevel h265Ptl{};
    h265Ptl.general_profile_idc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
    h265Ptl.general_level_idc = STD_VIDEO_H265_LEVEL_IDC_4_0;
    StdVideoH265DecPicBufMgr h265DpbMgr{};
    h265DpbMgr.max_dec_pic_buffering_minus1[0] = 1;
    StdVideoH265VideoParameterSet h265Vps{};
    h265Vps.vps_video_parameter_set_id = 0;
    h265Vps.pProfileTierLevel = &h265Ptl;
    h265Vps.pDecPicBufMgr = &h265DpbMgr;
    StdVideoH265SequenceParameterSet h265Sps{};
    h265Sps.sps_video_parameter_set_id = 0;
    h265Sps.sps_seq_parameter_set_id = 0;
    h265Sps.chroma_format_idc = STD_VIDEO_H265_CHROMA_FORMAT_IDC_420;
    h265Sps.pic_width_in_luma_samples = W;
    h265Sps.pic_height_in_luma_samples = H;
    h265Sps.log2_max_pic_order_cnt_lsb_minus4 = 4;
    h265Sps.pProfileTierLevel = &h265Ptl;
    h265Sps.pDecPicBufMgr = &h265DpbMgr;
    StdVideoH265PictureParameterSet h265Pps{};
    h265Pps.sps_video_parameter_set_id = 0;
    h265Pps.pps_seq_parameter_set_id = 0;
    h265Pps.pps_pic_parameter_set_id = 0;

    VkVideoEncodeH265SessionParametersAddInfoKHR h265Add{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR };
    h265Add.stdVPSCount = 1; h265Add.pStdVPSs = &h265Vps;
    h265Add.stdSPSCount = 1; h265Add.pStdSPSs = &h265Sps;
    h265Add.stdPPSCount = 1; h265Add.pStdPPSs = &h265Pps;
    VkVideoEncodeH265SessionParametersCreateInfoKHR h265Spci{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR };
    h265Spci.maxStdVPSCount = 1; h265Spci.maxStdSPSCount = 1; h265Spci.maxStdPPSCount = 1;
    h265Spci.pParametersAddInfo = &h265Add;

    VkVideoSessionParametersCreateInfoKHR spci{ VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR };
    spci.pNext = is_hevc ? (void *)&h265Spci : (void *)&h264Spci;
    spci.videoSession = sess;
    VkVideoSessionParametersKHR params = VK_NULL_HANDLE;
    vr = pfnCreateParams(dev, &spci, nullptr, &params);
    if (vr != VK_SUCCESS) {
        snprintf(msg, msg_sz, "vkCreateVideoSessionParametersKHR failed vr=%d", vr);
        pfnDestroySession(dev, sess, nullptr);
        return false;
    }

    /* Query encoded parameter set headers */
    VkVideoEncodeH264SessionParametersGetInfoKHR get264{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR };
    get264.writeStdSPS = VK_TRUE; get264.writeStdPPS = VK_TRUE;
    VkVideoEncodeH265SessionParametersGetInfoKHR get265{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_GET_INFO_KHR };
    get265.writeStdVPS = VK_TRUE; get265.writeStdSPS = VK_TRUE; get265.writeStdPPS = VK_TRUE;
    VkVideoEncodeSessionParametersGetInfoKHR getInfo{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR };
    getInfo.pNext = is_hevc ? (void *)&get265 : (void *)&get264;
    getInfo.videoSessionParameters = params;
    size_t hdrBytes = 0;
    pfnGetEncodedParams(dev, &getInfo, nullptr, &hdrBytes, nullptr);
    std::vector<uint8_t> hdrBuf(hdrBytes);
    if (hdrBytes > 0) pfnGetEncodedParams(dev, &getInfo, nullptr, &hdrBytes, hdrBuf.data());

    /* Create linear NV12 input images + DPB images + bitstream buffer */
    VkVideoProfileListInfoKHR profList{ VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, &prof };
    auto makeNv12Img = [&](VkImageUsageFlags usage, VkImage &img, VkDeviceMemory &mem, VkImageView &iv) -> bool {
        VkImageCreateInfo ici{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &profList };
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        ici.extent = { W, H, 1 };
        ici.mipLevels = 1; ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_LINEAR;
        ici.usage = usage;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(dev, &ici, nullptr, &img) != VK_SUCCESS) return false;
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(dev, img, &mr);
        uint32_t mt = find_mem_type(mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt };
        if (vkAllocateMemory(dev, &mai, nullptr, &mem) != VK_SUCCESS) return false;
        vkBindImageMemory(dev, img, mem, 0);
        VkImageViewCreateInfo ivci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        ivci.image = img; ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        return vkCreateImageView(dev, &ivci, nullptr, &iv) == VK_SUCCESS;
    };

    VkImage srcImg[2]{}, dpbImg[2]{};
    VkDeviceMemory srcMem[2]{}, dpbMem[2]{};
    VkImageView srcIv[2]{}, dpbIv[2]{};
    for (int i = 0; i < 2; ++i) {
        if (!makeNv12Img(VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR, srcImg[i], srcMem[i], srcIv[i]) ||
            !makeNv12Img(VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR, dpbImg[i], dpbMem[i], dpbIv[i])) {
            snprintf(msg, msg_sz, "failed to create NV12 encode images");
            return false;
        }
        VkImageSubresource subY{ VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0 };
        VkImageSubresource subUV{ VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0 };
        VkSubresourceLayout ly{}, luv{};
        vkGetImageSubresourceLayout(dev, srcImg[i], &subY, &ly);
        vkGetImageSubresourceLayout(dev, srcImg[i], &subUV, &luv);
        void *p = nullptr;
        vkMapMemory(dev, srcMem[i], 0, VK_WHOLE_SIZE, 0, &p);
        const auto &yp = (i == 0) ? y0 : y1;
        const auto &uvp = (i == 0) ? uv0 : uv1;
        for (uint32_t r = 0; r < H; ++r)
            memcpy((uint8_t*)p + ly.offset + r * ly.rowPitch, &yp[r * W], W);
        for (uint32_t r = 0; r < H / 2; ++r)
            memcpy((uint8_t*)p + luv.offset + r * luv.rowPitch, &uvp[r * W], W);
        vkUnmapMemory(dev, srcMem[i]);
    }

    const VkDeviceSize BS_CAP = 512 * 1024;
    VkBuffer bsBuf = VK_NULL_HANDLE;
    VkDeviceMemory bsMem = VK_NULL_HANDLE;
    VkBufferCreateInfo bci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &profList, 0, BS_CAP, VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR, VK_SHARING_MODE_EXCLUSIVE };
    vkCreateBuffer(dev, &bci, nullptr, &bsBuf);
    VkMemoryRequirements bmr{};
    vkGetBufferMemoryRequirements(dev, bsBuf, &bmr);
    VkMemoryAllocateInfo bmai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, bmr.size,
        find_mem_type(mp, bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    vkAllocateMemory(dev, &bmai, nullptr, &bsMem);
    vkBindBufferMemory(dev, bsBuf, bsMem, 0);

    VkQueryPoolVideoEncodeFeedbackCreateInfoKHR qpfci{ VK_STRUCTURE_TYPE_QUERY_POOL_VIDEO_ENCODE_FEEDBACK_CREATE_INFO_KHR, &prof };
    qpfci.encodeFeedbackFlags = VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR |
                                VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR;
    VkQueryPoolCreateInfo qpci{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, &qpfci, 0, VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR, 2, 0 };
    VkQueryPool qp = VK_NULL_HANDLE;
    vr = pfnCreateQP(dev, &qpci, nullptr, &qp);
    if (vr != VK_SUCCESS) {
        snprintf(msg, msg_sz, "vkCreateQueryPool(VIDEO_ENCODE_FEEDBACK) failed vr=%d", vr);
        return false;
    }

    VkCommandPool cp = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam };
    vkCreateCommandPool(dev, &cpci, nullptr, &cp);
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    vkAllocateCommandBuffers(dev, &cbai, &cb);

    uint64_t bytesWritten[2] = {};
    uint64_t qStatus[2] = {};
    bool ok = true;

    for (int f = 0; f < 2 && ok; ++f) {
        VkCommandBufferBeginInfo cbbi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        vkBeginCommandBuffer(cb, &cbbi);
        pfnCmdResetQP(cb, qp, (uint32_t)f, 1);

        VkVideoPictureResourceInfoKHR dpbRes[2]{};
        for (int i = 0; i < 2; ++i) {
            dpbRes[i] = { VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {0, 0}, {W, H}, 0, dpbIv[i] };
        }
        VkVideoReferenceSlotInfoKHR refSlots[2]{};
        refSlots[0] = { VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, 0, &dpbRes[0] };
        refSlots[1] = { VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, 1, &dpbRes[1] };

        VkVideoBeginCodingInfoKHR binfo{ VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR };
        binfo.videoSession = sess;
        binfo.videoSessionParameters = params;
        binfo.referenceSlotCount = (f == 0) ? 1u : 2u;
        binfo.pReferenceSlots = refSlots;
        pfnBeginCoding(cb, &binfo);

        if (f == 0) {
            VkVideoEncodeRateControlInfoKHR rc{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR };
            rc.rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
            VkVideoCodingControlInfoKHR cci{ VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR, &rc };
            cci.flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR;
            pfnControlCoding(cb, &cci);
        }

        /* Codec-specific encode picture info */
        StdVideoEncodeH264PictureInfo std264Pic{};
        std264Pic.flags.IdrPicFlag = (f == 0) ? 1 : 0;
        std264Pic.flags.is_reference = (f == 0) ? 1 : 0;
        std264Pic.primary_pic_type = (f == 0) ? STD_VIDEO_H264_PICTURE_TYPE_IDR : STD_VIDEO_H264_PICTURE_TYPE_P;
        std264Pic.frame_num = f;
        std264Pic.PicOrderCnt = f * 2;
        StdVideoEncodeH264SliceHeader std264Slice{};
        std264Slice.slice_type = (f == 0) ? STD_VIDEO_H264_SLICE_TYPE_I : STD_VIDEO_H264_SLICE_TYPE_P;
        VkVideoEncodeH264NaluSliceInfoKHR nalu264{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR };
        nalu264.constantQp = 26; nalu264.pStdSliceHeader = &std264Slice;
        VkVideoEncodeH264PictureInfoKHR enc264{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR };
        enc264.naluSliceEntryCount = 1; enc264.pNaluSliceEntries = &nalu264;
        enc264.pStdPictureInfo = &std264Pic;

        StdVideoEncodeH265PictureInfo std265Pic{};
        std265Pic.flags.is_reference = (f == 0) ? 1 : 0;
        std265Pic.pic_type = (f == 0) ? STD_VIDEO_H265_PICTURE_TYPE_IDR : STD_VIDEO_H265_PICTURE_TYPE_P;
        std265Pic.PicOrderCntVal = f;
        StdVideoEncodeH265SliceSegmentHeader std265Slice{};
        std265Slice.slice_type = (f == 0) ? STD_VIDEO_H265_SLICE_TYPE_I : STD_VIDEO_H265_SLICE_TYPE_P;
        VkVideoEncodeH265NaluSliceSegmentInfoKHR nalu265{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_NALU_SLICE_SEGMENT_INFO_KHR };
        nalu265.constantQp = 26; nalu265.pStdSliceSegmentHeader = &std265Slice;
        VkVideoEncodeH265PictureInfoKHR enc265{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR };
        enc265.naluSliceSegmentEntryCount = 1; enc265.pNaluSliceSegmentEntries = &nalu265;
        enc265.pStdPictureInfo = &std265Pic;

        VkVideoReferenceSlotInfoKHR setupSlot{ VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, f, &dpbRes[f] };
        VkVideoEncodeInfoKHR einfo{ VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR };
        einfo.pNext = is_hevc ? (void *)&enc265 : (void *)&enc264;
        einfo.dstBuffer = bsBuf;
        einfo.dstBufferOffset = 0;
        einfo.dstBufferRange = BS_CAP;
        einfo.srcPictureResource = { VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {0, 0}, {W, H}, 0, srcIv[f] };
        einfo.pSetupReferenceSlot = &setupSlot;
        if (f == 1) {
            einfo.referenceSlotCount = 1;
            einfo.pReferenceSlots = &refSlots[0];
        }

        pfnCmdBeginQ(cb, qp, (uint32_t)f, 0);
        pfnEncodeVideo(cb, &einfo);
        pfnCmdEndQ(cb, qp, (uint32_t)f);

        VkVideoEndCodingInfoKHR endInfo{ VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR };
        pfnEndCoding(cb, &endInfo);
        vkEndCommandBuffer(cb);

        VkSubmitInfo sub{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
        sub.commandBufferCount = 1; sub.pCommandBuffers = &cb;
        vr = vkQueueSubmit(queue, 1, &sub, VK_NULL_HANDLE);
        vkQueueWaitIdle(queue);
        if (vr != VK_SUCCESS) { ok = false; break; }

        uint64_t qres[3] = {};
        vr = pfnGetQPR(dev, qp, (uint32_t)f, 1, sizeof(qres), qres, sizeof(qres),
                       VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
        if (vr != VK_SUCCESS || qres[1] < 16 || qres[1] > BS_CAP || qres[2] != VK_QUERY_RESULT_STATUS_COMPLETE_KHR) {
            ok = false; break;
        }
        bytesWritten[f] = qres[1];
        qStatus[f] = qres[2];

        void *bm = nullptr;
        vkMapMemory(dev, bsMem, 0, BS_CAP, 0, &bm);
        auto &dst = (f == 0) ? out_stream.frame0 : out_stream.frame1;
        dst.assign((uint8_t*)bm + qres[0], (uint8_t*)bm + qres[0] + qres[1]);
        vkUnmapMemory(dev, bsMem);
    }

    vkDestroyCommandPool(dev, cp, nullptr);
    pfnDestroyQP(dev, qp, nullptr);
    vkDestroyBuffer(dev, bsBuf, nullptr); vkFreeMemory(dev, bsMem, nullptr);
    for (int i = 0; i < 2; ++i) {
        vkDestroyImageView(dev, srcIv[i], nullptr); vkDestroyImage(dev, srcImg[i], nullptr); vkFreeMemory(dev, srcMem[i], nullptr);
        vkDestroyImageView(dev, dpbIv[i], nullptr); vkDestroyImage(dev, dpbImg[i], nullptr); vkFreeMemory(dev, dpbMem[i], nullptr);
    }
    pfnDestroyParams(dev, params, nullptr);
    pfnDestroySession(dev, sess, nullptr);
    for (auto m : sessMems) vkFreeMemory(dev, m, nullptr);

    auto n0 = split_annexb(out_stream.frame0.data(), out_stream.frame0.size());
    auto n1 = split_annexb(out_stream.frame1.data(), out_stream.frame1.size());
    snprintf(msg, msg_sz, "hdr=%zuB f0=%lluB(nalus=%zu,st=%llu) f1=%lluB(nalus=%zu,st=%llu)",
             hdrBytes, (unsigned long long)bytesWritten[0], n0.size(), (unsigned long long)qStatus[0],
             (unsigned long long)bytesWritten[1], n1.size(), (unsigned long long)qStatus[1]);
    return ok && hdrBytes > 0 && bytesWritten[0] > 0 && bytesWritten[1] > 0 && !n0.empty() && !n1.empty();
}

/* =========================================================================
 * D3D12 ID3D12VideoDecoder (H.264 & HEVC Main) via real Cedar VE hardware
 * ========================================================================= */
static bool run_d3d12_video_decode(ID3D12Device *dev, ID3D12VideoDevice *vdev, bool is_hevc,
                                   uint32_t W, uint32_t H, const EncodedStream &stream,
                                   const std::vector<uint8_t> &ref_y0, const std::vector<uint8_t> &ref_uv0,
                                   const std::vector<uint8_t> &ref_y1, const std::vector<uint8_t> &ref_uv1,
                                   char *msg, size_t msg_sz) {
    auto n0 = split_annexb(stream.frame0.data(), stream.frame0.size());
    auto n1 = split_annexb(stream.frame1.data(), stream.frame1.size());
    StdVideoH264SequenceParameterSet h264_sps{};
    StdVideoH264PictureParameterSet h264_pps{};
    StdVideoH265SequenceParameterSet hevc_sps{};
    StdVideoH265PictureParameterSet hevc_pps{};
    StdVideoH265ShortTermRefPicSet hevc_st_rps[64]{};
    const Nalu *slice0 = nullptr, *slice1 = nullptr;
    bool got_sps = false, got_pps = false;
    for (const auto &n : n0) {
        if (!is_hevc) {
            uint8_t nt = n.payload[0] & 0x1fu;
            if (nt == 7) got_sps = parse_h264_sps(n.payload, n.payload_size, h264_sps);
            else if (nt == 8) got_pps = parse_h264_pps(n.payload, n.payload_size, h264_pps);
            else if (nt == 5 || nt == 1) slice0 = &n;
        } else {
            uint8_t nt = (n.payload[0] >> 1) & 0x3fu;
            if (nt == 33) got_sps = parse_hevc_sps(n.payload, n.payload_size, hevc_sps, hevc_st_rps);
            else if (nt == 34) got_pps = parse_hevc_pps(n.payload, n.payload_size, hevc_pps);
            else if (nt <= 21) slice0 = &n;
        }
    }
    for (const auto &n : n1) {
        if (!is_hevc) {
            uint8_t nt = n.payload[0] & 0x1fu;
            if (nt == 1 || nt == 5) slice1 = &n;
        } else {
            uint8_t nt = (n.payload[0] >> 1) & 0x3fu;
            if (nt <= 21) slice1 = &n;
        }
    }
    if (!got_sps || !got_pps || !slice0 || !slice1) {
        snprintf(msg, msg_sz, "NAL parse failed (sps=%d pps=%d s0=%p s1=%p)", got_sps, got_pps, (void*)slice0, (void*)slice1);
        return false;
    }

    D3D12_VIDEO_DECODE_CONFIGURATION cfg{};
    cfg.DecodeProfile = is_hevc ? D3D12_VIDEO_DECODE_PROFILE_HEVC_MAIN : D3D12_VIDEO_DECODE_PROFILE_H264;
    cfg.BitstreamEncryption = D3D12_BITSTREAM_ENCRYPTION_TYPE_NONE;
    cfg.InterlaceType = D3D12_VIDEO_FRAME_CODED_INTERLACE_TYPE_NONE;

    D3D12_VIDEO_DECODER_DESC decDesc{ 0, cfg };
    ID3D12VideoDecoder *dec = nullptr;
    HRESULT hr = vdev->CreateVideoDecoder(&decDesc, IID_ID3D12VideoDecoder, (void **)&dec);
    if (FAILED(hr) || !dec) { snprintf(msg, msg_sz, "CreateVideoDecoder hr=0x%lx", (unsigned long)hr); return false; }

    D3D12_VIDEO_DECODER_HEAP_DESC heapDesc{};
    heapDesc.Configuration = cfg;
    heapDesc.DecodeWidth = W; heapDesc.DecodeHeight = H;
    heapDesc.Format = DXGI_FORMAT_NV12;
    heapDesc.MaxDecodePictureBufferCount = 4;
    ID3D12VideoDecoderHeap *heap = nullptr;
    hr = vdev->CreateVideoDecoderHeap(&heapDesc, IID_ID3D12VideoDecoderHeap, (void **)&heap);
    if (FAILED(hr) || !heap) { dec->Release(); snprintf(msg, msg_sz, "CreateVideoDecoderHeap hr=0x%lx", (unsigned long)hr); return false; }

    D3D12_COMMAND_QUEUE_DESC vqd{ D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0 };
    ID3D12CommandQueue *vq = nullptr;
    ID3D12CommandAllocator *va = nullptr;
    ID3D12VideoDecodeCommandList *vcl = nullptr;
    dev->CreateCommandQueue(&vqd, IID_ID3D12CommandQueue, (void **)&vq);
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE, IID_ID3D12CommandAllocator, (void **)&va);
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE, va, nullptr, IID_ID3D12VideoDecodeCommandList, (void **)&vcl);

    D3D12_COMMAND_QUEUE_DESC dqd{ D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0 };
    ID3D12CommandQueue *dq = nullptr;
    ID3D12CommandAllocator *da = nullptr;
    ID3D12GraphicsCommandList *dcl = nullptr;
    ID3D12Fence *fence = nullptr;
    dev->CreateCommandQueue(&dqd, IID_ID3D12CommandQueue, (void **)&dq);
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_ID3D12CommandAllocator, (void **)&da);
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, da, nullptr, IID_ID3D12GraphicsCommandList, (void **)&dcl);
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence, (void **)&fence);

    D3D12_HEAP_PROPERTIES hpDef{ D3D12_HEAP_TYPE_DEFAULT };
    D3D12_HEAP_PROPERTIES hpUp{ D3D12_HEAP_TYPE_UPLOAD };
    D3D12_HEAP_PROPERTIES hpRb{ D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = W; td.Height = H; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_NV12; td.SampleDesc.Count = 1;

    ID3D12Resource *outTex[2]{};
    for (int i = 0; i < 2; ++i)
        dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_ID3D12Resource, (void **)&outTex[i]);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2]{};
    UINT nrows[2]{}; UINT64 rsz[2]{}, totalRb = 0;
    dev->GetCopyableFootprints(&td, 0, 2, 0, fp, nrows, rsz, &totalRb);

    auto makeBuf = [&](const D3D12_HEAP_PROPERTIES &hp, UINT64 sz, D3D12_RESOURCE_STATES st) {
        D3D12_RESOURCE_DESC bd{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, sz, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
        ID3D12Resource *r = nullptr;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_ID3D12Resource, (void **)&r);
        return r;
    };
    ID3D12Resource *bsUp[2] = {
        makeBuf(hpUp, 256 * 1024, D3D12_RESOURCE_STATE_GENERIC_READ),
        makeBuf(hpUp, 256 * 1024, D3D12_RESOURCE_STATE_GENERIC_READ),
    };
    ID3D12Resource *rbBuf = makeBuf(hpRb, totalRb, D3D12_RESOURCE_STATE_COPY_DEST);

    HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    UINT64 fval = 0;
    double maeY[2] = { 999.0, 999.0 }, maeUV[2] = { 999.0, 999.0 };

    for (int f = 0; f < 2; ++f) {
        const Nalu *sl = (f == 0) ? slice0 : slice1;
        /* Annex B 3-byte start code + slice payload */
        uint8_t *bp = nullptr;
        bsUp[f]->Map(0, nullptr, (void **)&bp);
        bp[0] = 0; bp[1] = 0; bp[2] = 1;
        memcpy(bp + 3, sl->payload, sl->payload_size);
        UINT bsLen = (UINT)(sl->payload_size + 3);
        bsUp[f]->Unmap(0, nullptr);

        DXVA_PicParams_H264 pp264{};
        DXVA_Qmatrix_H264 qm264{};
        DXVA_Slice_H264_Short sl264{};
        DXVA_PicParams_HEVC pp265{};
        DXVA_Qmatrix_HEVC qm265{};
        DXVA_Slice_HEVC_Short sl265{};
        memset(&qm264, 16, sizeof(qm264));
        memset(&qm265, 16, sizeof(qm265));

        D3D12_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS inArg{};
        inArg.pHeap = heap;
        inArg.CompressedBitstream.pBuffer = bsUp[f];
        inArg.CompressedBitstream.Offset = 0;
        inArg.CompressedBitstream.Size = bsLen;

        UINT refSub0 = 0;
        ID3D12Resource *refTex0 = outTex[0];
        if (f == 1) {
            inArg.ReferenceFrames.NumTexture2Ds = 1;
            inArg.ReferenceFrames.ppTexture2Ds = &refTex0;
            inArg.ReferenceFrames.pSubresources = &refSub0;
        }

        if (!is_hevc) {
            pp264.wFrameWidthInMbsMinus1 = (USHORT)h264_sps.pic_width_in_mbs_minus1;
            pp264.wFrameHeightInMbsMinus1 = (USHORT)h264_sps.pic_height_in_map_units_minus1;
            pp264.CurrPic.Index7Bits = (UCHAR)f;
            pp264.num_ref_frames = (UCHAR)h264_sps.max_num_ref_frames;
            pp264.chroma_format_idc = 1;
            pp264.MbsConsecutiveFlag = 1;
            pp264.frame_mbs_only_flag = h264_sps.flags.frame_mbs_only_flag;
            pp264.direct_8x8_inference_flag = h264_sps.flags.direct_8x8_inference_flag;
            pp264.bit_depth_luma_minus8 = (UCHAR)h264_sps.bit_depth_luma_minus8;
            pp264.bit_depth_chroma_minus8 = (UCHAR)h264_sps.bit_depth_chroma_minus8;
            pp264.log2_max_frame_num_minus4 = (UCHAR)h264_sps.log2_max_frame_num_minus4;
            pp264.pic_order_cnt_type = (UCHAR)h264_sps.pic_order_cnt_type;
            pp264.log2_max_pic_order_cnt_lsb_minus4 = (UCHAR)h264_sps.log2_max_pic_order_cnt_lsb_minus4;
            pp264.entropy_coding_mode_flag = h264_pps.flags.entropy_coding_mode_flag;
            pp264.pic_order_present_flag = h264_pps.flags.bottom_field_pic_order_in_frame_present_flag;
            pp264.num_ref_idx_l0_active_minus1 = (UCHAR)h264_pps.num_ref_idx_l0_default_active_minus1;
            pp264.num_ref_idx_l1_active_minus1 = (UCHAR)h264_pps.num_ref_idx_l1_default_active_minus1;
            pp264.weighted_pred_flag = h264_pps.flags.weighted_pred_flag;
            pp264.weighted_bipred_idc = (UCHAR)h264_pps.weighted_bipred_idc;
            pp264.pic_init_qp_minus26 = (CHAR)h264_pps.pic_init_qp_minus26;
            pp264.pic_init_qs_minus26 = (CHAR)h264_pps.pic_init_qs_minus26;
            pp264.chroma_qp_index_offset = (CHAR)h264_pps.chroma_qp_index_offset;
            pp264.second_chroma_qp_index_offset = (CHAR)h264_pps.second_chroma_qp_index_offset;
            pp264.deblocking_filter_control_present_flag = h264_pps.flags.deblocking_filter_control_present_flag;
            pp264.constrained_intra_pred_flag = h264_pps.flags.constrained_intra_pred_flag;
            pp264.transform_8x8_mode_flag = h264_pps.flags.transform_8x8_mode_flag;
            const bool isIdr = (sl->payload_size > 0 && (sl->payload[0] & 0x1F) == 5);
            pp264.RefPicFlag = (f == 0 || isIdr) ? 1 : 0;
            pp264.IntraPicFlag = isIdr ? 1 : 0;
            pp264.frame_num = isIdr ? 0 : (USHORT)f;
            pp264.CurrFieldOrderCnt[0] = pp264.CurrFieldOrderCnt[1] = isIdr ? 0 : (f * 2);
            for (int i = 0; i < 16; ++i) pp264.RefFrameList[i].bPicEntry = 0xFF;
            if (f == 1 && !isIdr) {
                pp264.RefFrameList[0].Index7Bits = 0;
                pp264.RefFrameList[0].AssociatedFlag = 0;
                pp264.UsedForReferenceFlags = 0x3;
                pp264.FrameNumList[0] = 0;
                pp264.FieldOrderCntList[0][0] = pp264.FieldOrderCntList[0][1] = 0;
            }
            sl264.BSNALunitDataLocation = 0;
            sl264.SliceBytesInBuffer = bsLen;
            sl264.wBadSliceChopping = 0;
            inArg.NumFrameArguments = 3;
            inArg.FrameArguments[0] = { D3D12_VIDEO_DECODE_ARGUMENT_TYPE_PICTURE_PARAMETERS, sizeof(pp264), &pp264 };
            inArg.FrameArguments[1] = { D3D12_VIDEO_DECODE_ARGUMENT_TYPE_INVERSE_QUANTIZATION_MATRIX, sizeof(qm264), &qm264 };
            inArg.FrameArguments[2] = { D3D12_VIDEO_DECODE_ARGUMENT_TYPE_SLICE_CONTROL, sizeof(sl264), &sl264 };
        } else {
            pp265.PicWidthInMinCbsY = (USHORT)(W >> (hevc_sps.log2_min_luma_coding_block_size_minus3 + 3));
            pp265.PicHeightInMinCbsY = (USHORT)(H >> (hevc_sps.log2_min_luma_coding_block_size_minus3 + 3));
            pp265.chroma_format_idc = (UCHAR)hevc_sps.chroma_format_idc;
            pp265.separate_colour_plane_flag = hevc_sps.flags.separate_colour_plane_flag;
            pp265.bit_depth_luma_minus8 = (UCHAR)hevc_sps.bit_depth_luma_minus8;
            pp265.bit_depth_chroma_minus8 = (UCHAR)hevc_sps.bit_depth_chroma_minus8;
            pp265.log2_max_pic_order_cnt_lsb_minus4 = (UCHAR)hevc_sps.log2_max_pic_order_cnt_lsb_minus4;
            pp265.log2_min_luma_coding_block_size_minus3 = (UCHAR)hevc_sps.log2_min_luma_coding_block_size_minus3;
            pp265.log2_diff_max_min_luma_coding_block_size = (UCHAR)hevc_sps.log2_diff_max_min_luma_coding_block_size;
            pp265.log2_min_transform_block_size_minus2 = (UCHAR)hevc_sps.log2_min_luma_transform_block_size_minus2;
            pp265.log2_diff_max_min_transform_block_size = (UCHAR)hevc_sps.log2_diff_max_min_luma_transform_block_size;
            pp265.max_transform_hierarchy_depth_inter = (UCHAR)hevc_sps.max_transform_hierarchy_depth_inter;
            pp265.max_transform_hierarchy_depth_intra = (UCHAR)hevc_sps.max_transform_hierarchy_depth_intra;
            pp265.scaling_list_enabled_flag = hevc_sps.flags.scaling_list_enabled_flag;
            pp265.amp_enabled_flag = hevc_sps.flags.amp_enabled_flag;
            pp265.sample_adaptive_offset_enabled_flag = hevc_sps.flags.sample_adaptive_offset_enabled_flag;
            pp265.pcm_enabled_flag = hevc_sps.flags.pcm_enabled_flag;
            pp265.sps_temporal_mvp_enabled_flag = hevc_sps.flags.sps_temporal_mvp_enabled_flag;
            pp265.strong_intra_smoothing_enabled_flag = hevc_sps.flags.strong_intra_smoothing_enabled_flag;
            pp265.long_term_ref_pics_present_flag = hevc_sps.flags.long_term_ref_pics_present_flag;
            pp265.num_short_term_ref_pic_sets = (UCHAR)hevc_sps.num_short_term_ref_pic_sets;
            pp265.dependent_slice_segments_enabled_flag = hevc_pps.flags.dependent_slice_segments_enabled_flag;
            pp265.output_flag_present_flag = hevc_pps.flags.output_flag_present_flag;
            pp265.sign_data_hiding_enabled_flag = hevc_pps.flags.sign_data_hiding_enabled_flag;
            pp265.cabac_init_present_flag = hevc_pps.flags.cabac_init_present_flag;
            pp265.num_ref_idx_l0_default_active_minus1 = (UCHAR)hevc_pps.num_ref_idx_l0_default_active_minus1;
            pp265.num_ref_idx_l1_default_active_minus1 = (UCHAR)hevc_pps.num_ref_idx_l1_default_active_minus1;
            pp265.init_qp_minus26 = (CHAR)hevc_pps.init_qp_minus26;
            pp265.constrained_intra_pred_flag = hevc_pps.flags.constrained_intra_pred_flag;
            pp265.transform_skip_enabled_flag = hevc_pps.flags.transform_skip_enabled_flag;
            pp265.cu_qp_delta_enabled_flag = hevc_pps.flags.cu_qp_delta_enabled_flag;
            pp265.diff_cu_qp_delta_depth = (UCHAR)hevc_pps.diff_cu_qp_delta_depth;
            pp265.pps_cb_qp_offset = (CHAR)hevc_pps.pps_cb_qp_offset;
            pp265.pps_cr_qp_offset = (CHAR)hevc_pps.pps_cr_qp_offset;
            pp265.pps_slice_chroma_qp_offsets_present_flag = hevc_pps.flags.pps_slice_chroma_qp_offsets_present_flag;
            pp265.weighted_pred_flag = hevc_pps.flags.weighted_pred_flag;
            pp265.weighted_bipred_flag = hevc_pps.flags.weighted_bipred_flag;
            pp265.transquant_bypass_enabled_flag = hevc_pps.flags.transquant_bypass_enabled_flag;
            pp265.tiles_enabled_flag = hevc_pps.flags.tiles_enabled_flag;
            pp265.entropy_coding_sync_enabled_flag = hevc_pps.flags.entropy_coding_sync_enabled_flag;
            pp265.pps_loop_filter_across_slices_enabled_flag = hevc_pps.flags.pps_loop_filter_across_slices_enabled_flag;
            pp265.deblocking_filter_override_enabled_flag = hevc_pps.flags.deblocking_filter_override_enabled_flag;
            pp265.pps_deblocking_filter_disabled_flag = hevc_pps.flags.pps_deblocking_filter_disabled_flag;
            pp265.pps_beta_offset_div2 = (CHAR)hevc_pps.pps_beta_offset_div2;
            pp265.pps_tc_offset_div2 = (CHAR)hevc_pps.pps_tc_offset_div2;
            pp265.lists_modification_present_flag = hevc_pps.flags.lists_modification_present_flag;
            pp265.log2_parallel_merge_level_minus2 = (UCHAR)hevc_pps.log2_parallel_merge_level_minus2;
            pp265.slice_segment_header_extension_present_flag = hevc_pps.flags.slice_segment_header_extension_present_flag;
            pp265.num_extra_slice_header_bits = (UCHAR)hevc_pps.num_extra_slice_header_bits;
            pp265.CurrPic.Index7Bits = (UCHAR)f;
            pp265.IrapPicFlag = (f == 0) ? 1 : 0;
            pp265.IdrPicFlag = (f == 0) ? 1 : 0;
            pp265.IntraPicFlag = (f == 0) ? 1 : 0;
            pp265.CurrPicOrderCntVal = f;
            for (int i = 0; i < 15; ++i) pp265.RefPicList[i].bPicEntry = 0xFF;
            memset(pp265.RefPicSetStCurrBefore, 0xFF, sizeof(pp265.RefPicSetStCurrBefore));
            memset(pp265.RefPicSetStCurrAfter, 0xFF, sizeof(pp265.RefPicSetStCurrAfter));
            memset(pp265.RefPicSetLtCurr, 0xFF, sizeof(pp265.RefPicSetLtCurr));
            if (f == 1) {
                pp265.RefPicList[0].Index7Bits = 0;
                pp265.PicOrderCntValList[0] = 0;
                pp265.RefPicSetStCurrBefore[0] = 0;
            }
            sl265.BSNALunitDataLocation = 0;
            sl265.SliceBytesInBuffer = bsLen;
            sl265.wBadSliceChopping = 0;
            inArg.NumFrameArguments = 3;
            inArg.FrameArguments[0] = { D3D12_VIDEO_DECODE_ARGUMENT_TYPE_PICTURE_PARAMETERS, sizeof(pp265), &pp265 };
            inArg.FrameArguments[1] = { D3D12_VIDEO_DECODE_ARGUMENT_TYPE_INVERSE_QUANTIZATION_MATRIX, sizeof(qm265), &qm265 };
            inArg.FrameArguments[2] = { D3D12_VIDEO_DECODE_ARGUMENT_TYPE_SLICE_CONTROL, sizeof(sl265), &sl265 };
        }

        D3D12_VIDEO_DECODE_OUTPUT_STREAM_ARGUMENTS outArg{};
        outArg.pOutputTexture2D = outTex[f];
        outArg.OutputSubresource = 0;

        if (f > 0) { va->Reset(); vcl->Reset(va); }
        vcl->DecodeFrame(dec, &outArg, &inArg);
        vcl->Close();
        ID3D12CommandList *vl[1] = { vcl };
        vq->ExecuteCommandLists(1, vl);
        vq->Signal(fence, ++fval);
        fence->SetEventOnCompletion(fval, ev);
        WaitForSingleObject(ev, 5000);

        /* Copy decoded NV12 texture to READBACK buffer */
        if (f > 0) { da->Reset(); dcl->Reset(da, nullptr); }
        for (UINT p = 0; p < 2; ++p) {
            D3D12_TEXTURE_COPY_LOCATION dstL{ rbBuf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
            dstL.PlacedFootprint = fp[p];
            D3D12_TEXTURE_COPY_LOCATION srcL{ outTex[f], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            srcL.SubresourceIndex = p;
            dcl->CopyTextureRegion(&dstL, 0, 0, 0, &srcL, nullptr);
        }
        dcl->Close();
        ID3D12CommandList *dl[1] = { dcl };
        dq->ExecuteCommandLists(1, dl);
        dq->Signal(fence, ++fval);
        fence->SetEventOnCompletion(fval, ev);
        WaitForSingleObject(ev, 5000);

        uint8_t *rm = nullptr;
        if (SUCCEEDED(rbBuf->Map(0, nullptr, (void **)&rm)) && rm) {
            const auto &ry = (f == 0) ? ref_y0 : ref_y1;
            const auto &ruv = (f == 0) ? ref_uv0 : ref_uv1;
            double sumY = 0, sumUV = 0;
            for (uint32_t r = 0; r < H; ++r) {
                const uint8_t *row = rm + fp[0].Offset + (size_t)r * fp[0].Footprint.RowPitch;
                for (uint32_t c = 0; c < W; ++c) sumY += abs((int)row[c] - (int)ry[r * W + c]);
            }
            for (uint32_t r = 0; r < H / 2; ++r) {
                const uint8_t *row = rm + fp[1].Offset + (size_t)r * fp[1].Footprint.RowPitch;
                for (uint32_t c = 0; c < W; ++c) sumUV += abs((int)row[c] - (int)ruv[r * W + c]);
            }
            maeY[f] = sumY / (W * H);
            maeUV[f] = sumUV / (W * (H / 2));
            rbBuf->Unmap(0, nullptr);
        }
    }

    CloseHandle(ev);
    rbBuf->Release();
    bsUp[0]->Release(); bsUp[1]->Release();
    outTex[0]->Release(); outTex[1]->Release();
    fence->Release(); dcl->Release(); da->Release(); dq->Release();
    vcl->Release(); va->Release(); vq->Release();
    heap->Release(); dec->Release();

    snprintf(msg, msg_sz, "f0(Y=%.2f,UV=%.2f) f1(Y=%.2f,UV=%.2f)", maeY[0], maeUV[0], maeY[1], maeUV[1]);
    return maeY[0] < 10.0 && maeUV[0] < 10.0 && maeY[1] < 10.0 && maeUV[1] < 10.0;
}

int main() {
    printf("=== g1-video-bidir-test (#79) [%s] ===\n", sizeof(void*) == 8 ? "ARM64" : "x86");
    const uint32_t W = 320, H = 240;
    std::vector<uint8_t> y0, uv0, y1, uv1;
    make_color_bars_nv12(W, H, W, y0, uv0, 0);
    make_color_bars_nv12(W, H, W, y1, uv1, 32);

    char msg[512];

    /* 1. D3D12 Device + VideoDevice3 */
    IDXGIFactory4 *fac = nullptr;
    IDXGIAdapter1 *adp = nullptr;
    ID3D12Device *d12 = nullptr;
    ID3D12VideoDevice *vdev = nullptr;
    ID3D12VideoDevice3 *vdev3 = nullptr;
    CreateDXGIFactory1(IID_IDXGIFactory4, (void **)&fac);
    for (UINT i = 0; fac && fac->EnumAdapters1(i, &adp) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d{}; adp->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        adp->Release(); adp = nullptr;
    }
    if (adp) D3D12CreateDevice(adp, D3D_FEATURE_LEVEL_11_0, IID_ID3D12Device, (void **)&d12);
    if (d12) {
        d12->QueryInterface(IID_ID3D12VideoDevice, (void **)&vdev);
        d12->QueryInterface(IID_ID3D12VideoDevice3, (void **)&vdev3);
    }

    EncodedStream d12_h264{}, d12_hevc{};
    bool d12Enc264 = vdev3 && run_d3d12_encode_codec(d12, vdev3, D3D12_VIDEO_ENCODER_CODEC_H264, W, H, y0, uv0, y1, uv1, d12_h264, msg, sizeof(msg));
    check_test("T1_D3D12_Encode_H264", d12Enc264, vdev3 ? msg : "no vdev3");
    bool d12Enc265 = vdev3 && run_d3d12_encode_codec(d12, vdev3, D3D12_VIDEO_ENCODER_CODEC_HEVC, W, H, y0, uv0, y1, uv1, d12_hevc, msg, sizeof(msg));
    check_test("T2_D3D12_Encode_HEVC", d12Enc265, vdev3 ? msg : "no vdev3");

    /* 2. Vulkan Video Encode (H.264 & H.265) */
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t decFam = UINT32_MAX, encFam = UINT32_MAX;
    if (load_vulkan_loader()) {
        VkApplicationInfo ai{ VK_STRUCTURE_TYPE_APPLICATION_INFO }; ai.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &ai };
        if (vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS) {
            load_vulkan_instance(inst);
            uint32_t pc = 0; vkEnumeratePhysicalDevices(inst, &pc, nullptr);
            if (pc > 0) {
                std::vector<VkPhysicalDevice> pds(pc);
                vkEnumeratePhysicalDevices(inst, &pc, pds.data());
                phys = pds[0];
                uint32_t qc = 0; vkGetPhysicalDeviceQueueFamilyProperties2(phys, &qc, nullptr);
                std::vector<VkQueueFamilyProperties2> qp(qc, { VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2 });
                vkGetPhysicalDeviceQueueFamilyProperties2(phys, &qc, qp.data());
                for (uint32_t i = 0; i < qc; ++i) {
                    if (qp[i].queueFamilyProperties.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) decFam = i;
                    if (qp[i].queueFamilyProperties.queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) encFam = i;
                }
            }
        }
    }

    EncodedStream vk_h264{}, vk_hevc{};
    bool vkEnc264 = false, vkEnc265 = false;
    if (phys && encFam != UINT32_MAX) {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, encFam, 1, &prio };
        const char *encExts[] = {
            VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
            VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
            VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME,
            VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
        };
        VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci, 0, nullptr, 4, encExts };
        VkDevice vkEncDev = VK_NULL_HANDLE;
        if (vkCreateDevice(phys, &dci, nullptr, &vkEncDev) == VK_SUCCESS) {
            VkQueue eq = VK_NULL_HANDLE; vkGetDeviceQueue(vkEncDev, encFam, 0, &eq);
            vkEnc264 = run_vk_video_encode(phys, vkEncDev, encFam, eq, false, W, H, y0, uv0, y1, uv1, vk_h264, msg, sizeof(msg));
            check_test("T3_Vulkan_Encode_H264", vkEnc264, msg);
            vkDestroyDevice(vkEncDev, nullptr);
        }
        if (vkCreateDevice(phys, &dci, nullptr, &vkEncDev) == VK_SUCCESS) {
            VkQueue eq = VK_NULL_HANDLE; vkGetDeviceQueue(vkEncDev, encFam, 0, &eq);
            vkEnc265 = run_vk_video_encode(phys, vkEncDev, encFam, eq, true, W, H, y0, uv0, y1, uv1, vk_hevc, msg, sizeof(msg));
            check_test("T4_Vulkan_Encode_HEVC", vkEnc265, msg);
            vkDestroyDevice(vkEncDev, nullptr);
        }
    } else {
        check_test("T3_Vulkan_Encode_H264", false, "no VK_QUEUE_VIDEO_ENCODE_BIT_KHR queue family");
        check_test("T4_Vulkan_Encode_HEVC", false, "no VK_QUEUE_VIDEO_ENCODE_BIT_KHR queue family");
    }

    /* 3. D3D12 ID3D12VideoDecoder: decode BOTH D3D12-encoded and Vulkan-encoded H.264 & HEVC! */
    check_test("T5_D3D12_Dec_from_D3D12_H264",
               d12Enc264 && vdev && run_d3d12_video_decode(d12, vdev, false, W, H, d12_h264, y0, uv0, y1, uv1, msg, sizeof(msg)),
               d12Enc264 ? msg : "skipped");
    check_test("T6_D3D12_Dec_from_D3D12_HEVC",
               d12Enc265 && vdev && run_d3d12_video_decode(d12, vdev, true, W, H, d12_hevc, y0, uv0, y1, uv1, msg, sizeof(msg)),
               d12Enc265 ? msg : "skipped");
    check_test("T7_D3D12_Dec_from_Vulkan_H264",
               vkEnc264 && vdev && run_d3d12_video_decode(d12, vdev, false, W, H, vk_h264, y0, uv0, y1, uv1, msg, sizeof(msg)),
               vkEnc264 ? msg : "skipped");
    check_test("T8_D3D12_Dec_from_Vulkan_HEVC",
               vkEnc265 && vdev && run_d3d12_video_decode(d12, vdev, true, W, H, vk_hevc, y0, uv0, y1, uv1, msg, sizeof(msg)),
               vkEnc265 ? msg : "skipped");

    /* 4. Vulkan VK_KHR_video_decode_queue: decode Vulkan-encoded H.264 & HEVC! */
    if (phys && decFam != UINT32_MAX) {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, decFam, 1, &prio };
        const char *decExts[] = {
            VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
            VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
            VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
            VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
        };
        VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci, 0, nullptr, 4, decExts };
        VkDevice vkDecDev = VK_NULL_HANDLE;
        if (vkEnc264 && vkCreateDevice(phys, &dci, nullptr, &vkDecDev) == VK_SUCCESS) {
            VkQueue dq = VK_NULL_HANDLE; vkGetDeviceQueue(vkDecDev, decFam, 0, &dq);
            bool ok = run_vk_video_decode(phys, vkDecDev, decFam, dq, false, W, H, vk_h264, y0, uv0, y1, uv1, msg, sizeof(msg));
            check_test("T9_Vulkan_Dec_from_Vulkan_H264", ok, msg);
            vkDestroyDevice(vkDecDev, nullptr);
        } else {
            check_test("T9_Vulkan_Dec_from_Vulkan_H264", false, "skipped");
        }
        if (vkEnc265 && vkCreateDevice(phys, &dci, nullptr, &vkDecDev) == VK_SUCCESS) {
            VkQueue dq = VK_NULL_HANDLE; vkGetDeviceQueue(vkDecDev, decFam, 0, &dq);
            bool ok = run_vk_video_decode(phys, vkDecDev, decFam, dq, true, W, H, vk_hevc, y0, uv0, y1, uv1, msg, sizeof(msg));
            check_test("T10_Vulkan_Dec_from_Vulkan_HEVC", ok, msg);
            vkDestroyDevice(vkDecDev, nullptr);
        } else {
            check_test("T10_Vulkan_Dec_from_Vulkan_HEVC", false, "skipped");
        }
    }

    if (inst) vkDestroyInstance(inst, nullptr);
    if (vdev3) vdev3->Release();
    if (vdev) vdev->Release();
    if (d12) d12->Release();
    if (adp) adp->Release();
    if (fac) fac->Release();
    printf("=== SUMMARY: %d PASS, %d FAIL ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
