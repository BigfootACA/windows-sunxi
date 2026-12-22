/* SPDX-License-Identifier: MIT */
/*
 * g1-video-enc-dec-test: End-to-end hardware verification for #75:
 *   Part A: D3D12 ID3D12VideoEncoder (H.264 & HEVC, CQP/CBR, IDR + P-frame,
 *           ResolveEncoderOutputMetadata -> real Annex B bitstreams)
 *   Part B: Vulkan VK_KHR_video_decode_queue (H.264 & H.265 decode of the
 *           bitstreams produced by Part A into NV12 VkImages + pixel MAE check)
 */
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <initguid.h>
#include <dxgi1_4.h>
#include <d3d12.h>
#include <d3d12video.h>
#include <vulkan/vulkan.h>

static PFN_vkGetInstanceProcAddr pfn_vkGetInstanceProcAddr = nullptr;
static PFN_vkGetDeviceProcAddr pfn_vkGetDeviceProcAddr = nullptr;
static PFN_vkCreateInstance pfn_vkCreateInstance = nullptr;
static PFN_vkDestroyInstance pfn_vkDestroyInstance = nullptr;
static PFN_vkEnumeratePhysicalDevices pfn_vkEnumeratePhysicalDevices = nullptr;
static PFN_vkEnumerateDeviceExtensionProperties pfn_vkEnumerateDeviceExtensionProperties = nullptr;
static PFN_vkGetPhysicalDeviceQueueFamilyProperties2 pfn_vkGetPhysicalDeviceQueueFamilyProperties2 = nullptr;
static PFN_vkGetPhysicalDeviceMemoryProperties pfn_vkGetPhysicalDeviceMemoryProperties = nullptr;
static PFN_vkCreateDevice pfn_vkCreateDevice = nullptr;
static PFN_vkDestroyDevice pfn_vkDestroyDevice = nullptr;
static PFN_vkGetDeviceQueue pfn_vkGetDeviceQueue = nullptr;
static PFN_vkCreateImage pfn_vkCreateImage = nullptr;
static PFN_vkDestroyImage pfn_vkDestroyImage = nullptr;
static PFN_vkGetImageMemoryRequirements pfn_vkGetImageMemoryRequirements = nullptr;
static PFN_vkBindImageMemory pfn_vkBindImageMemory = nullptr;
static PFN_vkCreateImageView pfn_vkCreateImageView = nullptr;
static PFN_vkDestroyImageView pfn_vkDestroyImageView = nullptr;
static PFN_vkGetImageSubresourceLayout pfn_vkGetImageSubresourceLayout = nullptr;
static PFN_vkCreateBuffer pfn_vkCreateBuffer = nullptr;
static PFN_vkDestroyBuffer pfn_vkDestroyBuffer = nullptr;
static PFN_vkGetBufferMemoryRequirements pfn_vkGetBufferMemoryRequirements = nullptr;
static PFN_vkBindBufferMemory pfn_vkBindBufferMemory = nullptr;
static PFN_vkAllocateMemory pfn_vkAllocateMemory = nullptr;
static PFN_vkFreeMemory pfn_vkFreeMemory = nullptr;
static PFN_vkMapMemory pfn_vkMapMemory = nullptr;
static PFN_vkUnmapMemory pfn_vkUnmapMemory = nullptr;
static PFN_vkCreateCommandPool pfn_vkCreateCommandPool = nullptr;
static PFN_vkDestroyCommandPool pfn_vkDestroyCommandPool = nullptr;
static PFN_vkAllocateCommandBuffers pfn_vkAllocateCommandBuffers = nullptr;
static PFN_vkBeginCommandBuffer pfn_vkBeginCommandBuffer = nullptr;
static PFN_vkEndCommandBuffer pfn_vkEndCommandBuffer = nullptr;
static PFN_vkQueueSubmit pfn_vkQueueSubmit = nullptr;
static PFN_vkQueueWaitIdle pfn_vkQueueWaitIdle = nullptr;

#define vkGetInstanceProcAddr pfn_vkGetInstanceProcAddr
#define vkGetDeviceProcAddr pfn_vkGetDeviceProcAddr
#define vkCreateInstance pfn_vkCreateInstance
#define vkDestroyInstance pfn_vkDestroyInstance
#define vkEnumeratePhysicalDevices pfn_vkEnumeratePhysicalDevices
#define vkEnumerateDeviceExtensionProperties pfn_vkEnumerateDeviceExtensionProperties
#define vkGetPhysicalDeviceQueueFamilyProperties2 pfn_vkGetPhysicalDeviceQueueFamilyProperties2
#define vkGetPhysicalDeviceMemoryProperties pfn_vkGetPhysicalDeviceMemoryProperties
#define vkCreateDevice pfn_vkCreateDevice
#define vkDestroyDevice pfn_vkDestroyDevice
#define vkGetDeviceQueue pfn_vkGetDeviceQueue
#define vkCreateImage pfn_vkCreateImage
#define vkDestroyImage pfn_vkDestroyImage
#define vkGetImageMemoryRequirements pfn_vkGetImageMemoryRequirements
#define vkBindImageMemory pfn_vkBindImageMemory
#define vkCreateImageView pfn_vkCreateImageView
#define vkDestroyImageView pfn_vkDestroyImageView
#define vkGetImageSubresourceLayout pfn_vkGetImageSubresourceLayout
#define vkCreateBuffer pfn_vkCreateBuffer
#define vkDestroyBuffer pfn_vkDestroyBuffer
#define vkGetBufferMemoryRequirements pfn_vkGetBufferMemoryRequirements
#define vkBindBufferMemory pfn_vkBindBufferMemory
#define vkAllocateMemory pfn_vkAllocateMemory
#define vkFreeMemory pfn_vkFreeMemory
#define vkMapMemory pfn_vkMapMemory
#define vkUnmapMemory pfn_vkUnmapMemory
#define vkCreateCommandPool pfn_vkCreateCommandPool
#define vkDestroyCommandPool pfn_vkDestroyCommandPool
#define vkAllocateCommandBuffers pfn_vkAllocateCommandBuffers
#define vkBeginCommandBuffer pfn_vkBeginCommandBuffer
#define vkEndCommandBuffer pfn_vkEndCommandBuffer
#define vkQueueSubmit pfn_vkQueueSubmit
#define vkQueueWaitIdle pfn_vkQueueWaitIdle

static bool load_vulkan_loader() {
    const char *override_dll = getenv("SUNXI_VK_ICD_DLL");
    HMODULE h = LoadLibraryA((override_dll && override_dll[0]) ? override_dll : "vulkan-1.dll");
    if (!h) return false;
    pfn_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)GetProcAddress(
        h, (override_dll && override_dll[0]) ? "vk_icdGetInstanceProcAddr" : "vkGetInstanceProcAddr");
    if (!pfn_vkGetInstanceProcAddr)
        pfn_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)GetProcAddress(h, "vkGetInstanceProcAddr");
    if (!pfn_vkGetInstanceProcAddr) return false;
    pfn_vkCreateInstance = (PFN_vkCreateInstance)pfn_vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    return pfn_vkCreateInstance != nullptr;
}

static void load_vulkan_instance(VkInstance inst) {
#define L(fn) pfn_##fn = (PFN_##fn)pfn_vkGetInstanceProcAddr(inst, #fn)
    L(vkGetDeviceProcAddr);
    L(vkDestroyInstance);
    L(vkEnumeratePhysicalDevices);
    L(vkEnumerateDeviceExtensionProperties);
    L(vkGetPhysicalDeviceQueueFamilyProperties2);
    L(vkGetPhysicalDeviceMemoryProperties);
    L(vkCreateDevice);
    L(vkDestroyDevice);
    L(vkGetDeviceQueue);
    L(vkCreateImage);
    L(vkDestroyImage);
    L(vkGetImageMemoryRequirements);
    L(vkBindImageMemory);
    L(vkCreateImageView);
    L(vkDestroyImageView);
    L(vkGetImageSubresourceLayout);
    L(vkCreateBuffer);
    L(vkDestroyBuffer);
    L(vkGetBufferMemoryRequirements);
    L(vkBindBufferMemory);
    L(vkAllocateMemory);
    L(vkFreeMemory);
    L(vkMapMemory);
    L(vkUnmapMemory);
    L(vkCreateCommandPool);
    L(vkDestroyCommandPool);
    L(vkAllocateCommandBuffers);
    L(vkBeginCommandBuffer);
    L(vkEndCommandBuffer);
    L(vkQueueSubmit);
    L(vkQueueWaitIdle);
#undef L
}

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static int g_pass = 0, g_fail = 0;

static void check_test(const char *name, bool ok, const char *detail) {
    if (ok) {
        g_pass++;
        printf("[PASS] %s: %s\n", name, detail);
    } else {
        g_fail++;
        printf("[FAIL] %s: %s\n", name, detail);
    }
    fflush(stdout);
}

/* =========================================================================
 * Minimal Annex B NALU splitter + RBSP bit reader for SPS/PPS parsing
 * ========================================================================= */

struct Nalu {
    const uint8_t *data; /* includes start code */
    size_t size;
    const uint8_t *payload; /* starts at NAL header byte */
    size_t payload_size;
};

static std::vector<Nalu> split_annexb(const uint8_t *buf, size_t len) {
    std::vector<size_t> sc_pos, sc_len;
    for (size_t i = 0; i + 3 <= len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0) {
            if (i + 4 <= len && buf[i + 2] == 0 && buf[i + 3] == 1) {
                sc_pos.push_back(i);
                sc_len.push_back(4);
                i += 3;
            } else if (buf[i + 2] == 1) {
                sc_pos.push_back(i);
                sc_len.push_back(3);
                i += 2;
            }
        }
    }
    std::vector<Nalu> out;
    for (size_t k = 0; k < sc_pos.size(); k++) {
        size_t s = sc_pos[k];
        size_t e = (k + 1 < sc_pos.size()) ? sc_pos[k + 1] : len;
        Nalu n{};
        n.data = buf + s;
        n.size = e - s;
        n.payload = buf + s + sc_len[k];
        n.payload_size = e - (s + sc_len[k]);
        if (n.payload_size > 0)
            out.push_back(n);
    }
    return out;
}

struct Rbsp {
    const uint8_t *p;
    size_t len, pos;
    uint32_t zeros;
    uint8_t cur;
    uint32_t left;
    Rbsp(const uint8_t *d, size_t l, size_t hdr)
        : p(d), len(l), pos(hdr), zeros(0), cur(0), left(0) {}
    uint8_t next_byte() {
        while (pos < len) {
            uint8_t b = p[pos++];
            if (zeros == 2 && b == 3) { zeros = 0; continue; }
            zeros = (b == 0) ? (zeros < 2 ? zeros + 1 : 2) : 0;
            return b;
        }
        return 0;
    }
    uint32_t u(uint32_t n) {
        uint32_t v = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (left == 0) { cur = next_byte(); left = 8; }
            left--;
            v = (v << 1) | ((cur >> left) & 1u);
        }
        return v;
    }
    uint32_t ue() {
        uint32_t z = 0;
        while (z < 31 && u(1) == 0) z++;
        return z == 0 ? 0 : ((1u << z) - 1u) + u(z);
    }
    int32_t se() {
        uint32_t v = ue();
        return v == 0 ? 0 : ((v & 1u) ? (int32_t)((v + 1u) >> 1) : -(int32_t)(v >> 1));
    }
};

static bool parse_h264_sps(const uint8_t *nal, size_t len, StdVideoH264SequenceParameterSet &sps) {
    memset(&sps, 0, sizeof(sps));
    if (len < 4) return false;
    Rbsp r(nal, len, 1);
    sps.profile_idc = (StdVideoH264ProfileIdc)r.u(8);
    uint32_t cf = r.u(8);
    sps.flags.constraint_set0_flag = (cf >> 7) & 1;
    sps.flags.constraint_set1_flag = (cf >> 6) & 1;
    sps.flags.constraint_set2_flag = (cf >> 5) & 1;
    sps.flags.constraint_set3_flag = (cf >> 4) & 1;
    sps.flags.constraint_set4_flag = (cf >> 3) & 1;
    sps.flags.constraint_set5_flag = (cf >> 2) & 1;
    sps.level_idc = (StdVideoH264LevelIdc)r.u(8);
    sps.seq_parameter_set_id = (uint8_t)r.ue();
    sps.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
    if (sps.profile_idc == 100 || sps.profile_idc == 110 || sps.profile_idc == 122 ||
        sps.profile_idc == 244 || sps.profile_idc == 44 || sps.profile_idc == 83 ||
        sps.profile_idc == 86 || sps.profile_idc == 118 || sps.profile_idc == 128) {
        sps.chroma_format_idc = (StdVideoH264ChromaFormatIdc)r.ue();
        if (sps.chroma_format_idc == 3) sps.flags.separate_colour_plane_flag = r.u(1);
        sps.bit_depth_luma_minus8 = (uint8_t)r.ue();
        sps.bit_depth_chroma_minus8 = (uint8_t)r.ue();
        sps.flags.qpprime_y_zero_transform_bypass_flag = r.u(1);
        sps.flags.seq_scaling_matrix_present_flag = r.u(1);
        if (sps.flags.seq_scaling_matrix_present_flag) {
            int cnt = (sps.chroma_format_idc != 3) ? 8 : 12;
            for (int i = 0; i < cnt; i++) {
                if (r.u(1)) {
                    int sz = (i < 6) ? 16 : 64;
                    int last = 8, next = 8;
                    for (int j = 0; j < sz; j++) {
                        if (next != 0) next = (last + r.se() + 256) % 256;
                        last = (next == 0) ? last : next;
                    }
                }
            }
        }
    }
    sps.log2_max_frame_num_minus4 = (uint8_t)r.ue();
    sps.pic_order_cnt_type = (StdVideoH264PocType)r.ue();
    if (sps.pic_order_cnt_type == 0) {
        sps.log2_max_pic_order_cnt_lsb_minus4 = (uint8_t)r.ue();
    } else if (sps.pic_order_cnt_type == 1) {
        sps.flags.delta_pic_order_always_zero_flag = r.u(1);
        sps.offset_for_non_ref_pic = r.se();
        sps.offset_for_top_to_bottom_field = r.se();
        sps.num_ref_frames_in_pic_order_cnt_cycle = (uint8_t)r.ue();
        for (uint32_t i = 0; i < sps.num_ref_frames_in_pic_order_cnt_cycle; i++)
            (void)r.se();
    }
    sps.max_num_ref_frames = (uint8_t)r.ue();
    sps.flags.gaps_in_frame_num_value_allowed_flag = r.u(1);
    sps.pic_width_in_mbs_minus1 = r.ue();
    sps.pic_height_in_map_units_minus1 = r.ue();
    sps.flags.frame_mbs_only_flag = r.u(1);
    if (!sps.flags.frame_mbs_only_flag) sps.flags.mb_adaptive_frame_field_flag = r.u(1);
    sps.flags.direct_8x8_inference_flag = r.u(1);
    sps.flags.frame_cropping_flag = r.u(1);
    if (sps.flags.frame_cropping_flag) {
        sps.frame_crop_left_offset = r.ue();
        sps.frame_crop_right_offset = r.ue();
        sps.frame_crop_top_offset = r.ue();
        sps.frame_crop_bottom_offset = r.ue();
    }
    return true;
}

static bool parse_h264_pps(const uint8_t *nal, size_t len, StdVideoH264PictureParameterSet &pps) {
    memset(&pps, 0, sizeof(pps));
    if (len < 2) return false;
    Rbsp r(nal, len, 1);
    pps.pic_parameter_set_id = (uint8_t)r.ue();
    pps.seq_parameter_set_id = (uint8_t)r.ue();
    pps.flags.entropy_coding_mode_flag = r.u(1);
    pps.flags.bottom_field_pic_order_in_frame_present_flag = r.u(1);
    uint32_t nsg = r.ue();
    (void)nsg;
    pps.num_ref_idx_l0_default_active_minus1 = (uint8_t)r.ue();
    pps.num_ref_idx_l1_default_active_minus1 = (uint8_t)r.ue();
    pps.flags.weighted_pred_flag = r.u(1);
    pps.weighted_bipred_idc = (StdVideoH264WeightedBipredIdc)r.u(2);
    pps.pic_init_qp_minus26 = (int8_t)r.se();
    pps.pic_init_qs_minus26 = (int8_t)r.se();
    pps.chroma_qp_index_offset = (int8_t)r.se();
    pps.flags.deblocking_filter_control_present_flag = r.u(1);
    pps.flags.constrained_intra_pred_flag = r.u(1);
    pps.flags.redundant_pic_cnt_present_flag = r.u(1);
    pps.second_chroma_qp_index_offset = pps.chroma_qp_index_offset;
    /* Check H.264 more_rbsp_data(): find the last non-zero byte and its lowest set bit (the RBSP stop bit). */
    size_t eff_len = len;
    while (eff_len > 1 && nal[eff_len - 1] == 0) eff_len--;
    if (eff_len > 1) {
        uint8_t last_b = nal[eff_len - 1];
        uint32_t trailing_zeros = 0;
        while (trailing_zeros < 8 && ((last_b >> trailing_zeros) & 1u) == 0u) trailing_zeros++;
        /* Total payload bits before the RBSP stop bit (approximate without EPB in tiny PPS) */
        size_t stop_byte = eff_len - 1;
        uint32_t stop_bits_left_in_byte = trailing_zeros + 1u; /* stop bit + trailing 0s */
        bool has_more = (r.pos <= stop_byte) &&
                        ((r.pos < stop_byte) || (r.left > stop_bits_left_in_byte));
        if (has_more) {
            pps.flags.transform_8x8_mode_flag = r.u(1);
            pps.flags.pic_scaling_matrix_present_flag = r.u(1);
            if (!pps.flags.pic_scaling_matrix_present_flag) {
                bool has_more2 = (r.pos <= stop_byte) &&
                                 ((r.pos < stop_byte) || (r.left > stop_bits_left_in_byte));
                if (has_more2)
                    pps.second_chroma_qp_index_offset = (int8_t)r.se();
            }
        }
    }
    return true;
}

static void skip_hevc_ptl(Rbsp &r, uint32_t max_sub_layers_minus1) {
    r.u(2); r.u(1); r.u(5);
    r.u(32);
    r.u(1); r.u(1); r.u(1); r.u(1);
    r.u(32); r.u(12);
    r.u(8); /* general_level_idc */
    uint8_t sp[8] = {}, sl[8] = {};
    for (uint32_t i = 0; i < max_sub_layers_minus1; i++) { sp[i] = (uint8_t)r.u(1); sl[i] = (uint8_t)r.u(1); }
    if (max_sub_layers_minus1 > 0)
        for (uint32_t i = max_sub_layers_minus1; i < 8; i++) r.u(2);
    for (uint32_t i = 0; i < max_sub_layers_minus1; i++) {
        if (sp[i]) { r.u(32); r.u(32); r.u(24); }
        if (sl[i]) r.u(8);
    }
}

static bool parse_hevc_sps(const uint8_t *nal, size_t len,
                           StdVideoH265SequenceParameterSet &sps,
                           StdVideoH265ShortTermRefPicSet st_rps[64]) {
    memset(&sps, 0, sizeof(sps));
    memset(st_rps, 0, sizeof(StdVideoH265ShortTermRefPicSet) * 64);
    if (len < 6) return false;
    Rbsp r(nal, len, 2);
    sps.sps_video_parameter_set_id = (uint8_t)r.u(4);
    sps.sps_max_sub_layers_minus1 = (uint8_t)r.u(3);
    sps.flags.sps_temporal_id_nesting_flag = r.u(1);
    skip_hevc_ptl(r, sps.sps_max_sub_layers_minus1);
    sps.sps_seq_parameter_set_id = (uint8_t)r.ue();
    sps.chroma_format_idc = (StdVideoH265ChromaFormatIdc)r.ue();
    if (sps.chroma_format_idc == 3) sps.flags.separate_colour_plane_flag = r.u(1);
    sps.pic_width_in_luma_samples = r.ue();
    sps.pic_height_in_luma_samples = r.ue();
    sps.flags.conformance_window_flag = r.u(1);
    if (sps.flags.conformance_window_flag) {
        sps.conf_win_left_offset = r.ue();
        sps.conf_win_right_offset = r.ue();
        sps.conf_win_top_offset = r.ue();
        sps.conf_win_bottom_offset = r.ue();
    }
    sps.bit_depth_luma_minus8 = (uint8_t)r.ue();
    sps.bit_depth_chroma_minus8 = (uint8_t)r.ue();
    sps.log2_max_pic_order_cnt_lsb_minus4 = (uint8_t)r.ue();
    uint32_t sub_ord = r.u(1);
    for (uint32_t i = sub_ord ? 0 : sps.sps_max_sub_layers_minus1; i <= sps.sps_max_sub_layers_minus1; i++) {
        (void)r.ue(); (void)r.ue(); (void)r.ue();
    }
    sps.log2_min_luma_coding_block_size_minus3 = (uint8_t)r.ue();
    sps.log2_diff_max_min_luma_coding_block_size = (uint8_t)r.ue();
    sps.log2_min_luma_transform_block_size_minus2 = (uint8_t)r.ue();
    sps.log2_diff_max_min_luma_transform_block_size = (uint8_t)r.ue();
    sps.max_transform_hierarchy_depth_inter = (uint8_t)r.ue();
    sps.max_transform_hierarchy_depth_intra = (uint8_t)r.ue();
    sps.flags.scaling_list_enabled_flag = r.u(1);
    if (sps.flags.scaling_list_enabled_flag) {
        sps.flags.sps_scaling_list_data_present_flag = r.u(1);
    }
    sps.flags.amp_enabled_flag = r.u(1);
    sps.flags.sample_adaptive_offset_enabled_flag = r.u(1);
    sps.flags.pcm_enabled_flag = r.u(1);
    if (sps.flags.pcm_enabled_flag) {
        sps.pcm_sample_bit_depth_luma_minus1 = (uint8_t)r.u(4);
        sps.pcm_sample_bit_depth_chroma_minus1 = (uint8_t)r.u(4);
        sps.log2_min_pcm_luma_coding_block_size_minus3 = (uint8_t)r.ue();
        sps.log2_diff_max_min_pcm_luma_coding_block_size = (uint8_t)r.ue();
        sps.flags.pcm_loop_filter_disabled_flag = r.u(1);
    }
    sps.num_short_term_ref_pic_sets = (uint8_t)r.ue();
    sps.pShortTermRefPicSet = st_rps;
    uint32_t rps_num_delta_pocs[64] = {};
    for (uint32_t i = 0; i < sps.num_short_term_ref_pic_sets && i < 64; i++) {
        uint32_t inter_pred = (i != 0) ? r.u(1) : 0;
        if (!inter_pred) {
            st_rps[i].num_negative_pics = (uint8_t)r.ue();
            st_rps[i].num_positive_pics = (uint8_t)r.ue();
            for (uint32_t j = 0; j < st_rps[i].num_negative_pics; j++) {
                st_rps[i].delta_poc_s0_minus1[j] = (uint16_t)r.ue();
                if (r.u(1)) st_rps[i].used_by_curr_pic_s0_flag |= (1u << j);
            }
            for (uint32_t j = 0; j < st_rps[i].num_positive_pics; j++) {
                st_rps[i].delta_poc_s1_minus1[j] = (uint16_t)r.ue();
                if (r.u(1)) st_rps[i].used_by_curr_pic_s1_flag |= (1u << j);
            }
            rps_num_delta_pocs[i] = st_rps[i].num_negative_pics + st_rps[i].num_positive_pics;
        } else {
            /* ITU-T H.265 7.3.7 inter_ref_pic_set_prediction_flag == 1 (stRpsIdx < num_short_term_ref_pic_sets -> RefRpsIdx = i - 1) */
            uint32_t ref_idx = i - 1u;
            (void)r.u(1); /* delta_rps_sign */
            (void)r.ue(); /* abs_delta_rps_minus1 */
            uint32_t cnt = 0;
            for (uint32_t j = 0; j <= rps_num_delta_pocs[ref_idx]; j++) {
                uint32_t used = r.u(1);
                uint32_t use_delta = used ? 1u : r.u(1);
                if (used || use_delta) cnt++;
            }
            st_rps[i] = st_rps[ref_idx];
            rps_num_delta_pocs[i] = cnt;
        }
    }
    sps.flags.long_term_ref_pics_present_flag = r.u(1);
    if (sps.flags.long_term_ref_pics_present_flag) {
        sps.num_long_term_ref_pics_sps = (uint8_t)r.ue();
        for (uint32_t i = 0; i < sps.num_long_term_ref_pics_sps; i++) {
            r.u(sps.log2_max_pic_order_cnt_lsb_minus4 + 4u);
            r.u(1);
        }
    }
    sps.flags.sps_temporal_mvp_enabled_flag = r.u(1);
    sps.flags.strong_intra_smoothing_enabled_flag = r.u(1);
    return true;
}

static bool parse_hevc_pps(const uint8_t *nal, size_t len, StdVideoH265PictureParameterSet &pps) {
    memset(&pps, 0, sizeof(pps));
    if (len < 4) return false;
    Rbsp r(nal, len, 2);
    pps.pps_pic_parameter_set_id = (uint8_t)r.ue();
    pps.pps_seq_parameter_set_id = (uint8_t)r.ue();
    pps.flags.dependent_slice_segments_enabled_flag = r.u(1);
    pps.flags.output_flag_present_flag = r.u(1);
    pps.num_extra_slice_header_bits = (uint8_t)r.u(3);
    pps.flags.sign_data_hiding_enabled_flag = r.u(1);
    pps.flags.cabac_init_present_flag = r.u(1);
    pps.num_ref_idx_l0_default_active_minus1 = (uint8_t)r.ue();
    pps.num_ref_idx_l1_default_active_minus1 = (uint8_t)r.ue();
    pps.init_qp_minus26 = (int8_t)r.se();
    pps.flags.constrained_intra_pred_flag = r.u(1);
    pps.flags.transform_skip_enabled_flag = r.u(1);
    pps.flags.cu_qp_delta_enabled_flag = r.u(1);
    if (pps.flags.cu_qp_delta_enabled_flag) pps.diff_cu_qp_delta_depth = (uint8_t)r.ue();
    pps.pps_cb_qp_offset = (int8_t)r.se();
    pps.pps_cr_qp_offset = (int8_t)r.se();
    pps.flags.pps_slice_chroma_qp_offsets_present_flag = r.u(1);
    pps.flags.weighted_pred_flag = r.u(1);
    pps.flags.weighted_bipred_flag = r.u(1);
    pps.flags.transquant_bypass_enabled_flag = r.u(1);
    pps.flags.tiles_enabled_flag = r.u(1);
    pps.flags.entropy_coding_sync_enabled_flag = r.u(1);
    if (pps.flags.tiles_enabled_flag) {
        pps.num_tile_columns_minus1 = (uint8_t)r.ue();
        pps.num_tile_rows_minus1 = (uint8_t)r.ue();
        pps.flags.uniform_spacing_flag = r.u(1);
        if (!pps.flags.uniform_spacing_flag) {
            for (uint32_t i = 0; i < pps.num_tile_columns_minus1; i++) (void)r.ue();
            for (uint32_t i = 0; i < pps.num_tile_rows_minus1; i++) (void)r.ue();
        }
        pps.flags.loop_filter_across_tiles_enabled_flag = r.u(1);
    }
    pps.flags.pps_loop_filter_across_slices_enabled_flag = r.u(1);
    pps.flags.deblocking_filter_control_present_flag = r.u(1);
    if (pps.flags.deblocking_filter_control_present_flag) {
        pps.flags.deblocking_filter_override_enabled_flag = r.u(1);
        pps.flags.pps_deblocking_filter_disabled_flag = r.u(1);
        if (!pps.flags.pps_deblocking_filter_disabled_flag) {
            pps.pps_beta_offset_div2 = (int8_t)r.se();
            pps.pps_tc_offset_div2 = (int8_t)r.se();
        }
    }
    pps.flags.pps_scaling_list_data_present_flag = r.u(1);
    pps.flags.lists_modification_present_flag = r.u(1);
    pps.log2_parallel_merge_level_minus2 = (uint8_t)r.ue();
    pps.flags.slice_segment_header_extension_present_flag = r.u(1);
    return true;
}

/* Generate 4-quadrant color bars NV12 buffer (distinct Y/U/V per quadrant) */
static void make_color_bars_nv12(uint32_t w, uint32_t h, uint32_t stride,
                                 std::vector<uint8_t> &y_plane,
                                 std::vector<uint8_t> &uv_plane,
                                 int shift_px) {
    y_plane.assign((size_t)stride * h, 16);
    uv_plane.assign((size_t)stride * (h / 2), 128);
    /* 4 colors: red, green, blue, yellow (BT.601 limited) */
    const uint8_t Ys[4] = { 81, 145, 41, 210 };
    const uint8_t Us[4] = { 90,  54, 240, 16 };
    const uint8_t Vs[4] = { 240, 34, 110, 146 };
    for (uint32_t y = 0; y < h; y++) {
        uint32_t qy = (y >= h / 2) ? 2u : 0u;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t sx = (x + (uint32_t)shift_px) % w;
            uint32_t q = qy + ((sx >= w / 2) ? 1u : 0u);
            y_plane[(size_t)y * stride + x] = Ys[q];
        }
    }
    for (uint32_t y = 0; y < h / 2; y++) {
        uint32_t qy = (y * 2 >= h / 2) ? 2u : 0u;
        for (uint32_t x = 0; x < w / 2; x++) {
            uint32_t sx = (x * 2 + (uint32_t)shift_px) % w;
            uint32_t q = qy + ((sx >= w / 2) ? 1u : 0u);
            uv_plane[(size_t)y * stride + x * 2 + 0] = Us[q];
            uv_plane[(size_t)y * stride + x * 2 + 1] = Vs[q];
        }
    }
}

static void compute_nv12_mae(uint32_t w, uint32_t h,
                             const uint8_t *ref_y, uint32_t ref_stride,
                             const uint8_t *ref_uv,
                             const uint8_t *dec_y, uint32_t dec_stride,
                             const uint8_t *dec_uv,
                             double &mae_y, double &mae_uv) {
    double sy = 0, suv = 0;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            sy += std::abs((int)ref_y[(size_t)y * ref_stride + x] - (int)dec_y[(size_t)y * dec_stride + x]);
    for (uint32_t y = 0; y < h / 2; y++)
        for (uint32_t x = 0; x < w; x++)
            suv += std::abs((int)ref_uv[(size_t)y * ref_stride + x] - (int)dec_uv[(size_t)y * dec_stride + x]);
    mae_y = sy / ((double)w * h);
    mae_uv = suv / ((double)w * (h / 2));
}

/* =========================================================================
 * Part A: D3D12 ID3D12VideoEncoder test
 * ========================================================================= */

struct EncodedStream {
    std::vector<uint8_t> frame0; /* IDR + parameter sets */
    std::vector<uint8_t> frame1; /* P-frame */
};

static bool run_d3d12_encode_codec(ID3D12Device *dev,
                                   ID3D12VideoDevice3 *vdev,
                                   D3D12_VIDEO_ENCODER_CODEC codec,
                                   uint32_t W, uint32_t H,
                                   const std::vector<uint8_t> &y0, const std::vector<uint8_t> &uv0,
                                   const std::vector<uint8_t> &y1, const std::vector<uint8_t> &uv1,
                                   EncodedStream &out_stream,
                                   char *msg, size_t msg_sz) {
    bool is_hevc = (codec == D3D12_VIDEO_ENCODER_CODEC_HEVC);

    /* 1. Check encoder support */
    D3D12_VIDEO_ENCODER_PROFILE_H264 h264_prof = D3D12_VIDEO_ENCODER_PROFILE_H264_MAIN;
    D3D12_VIDEO_ENCODER_PROFILE_HEVC hevc_prof = D3D12_VIDEO_ENCODER_PROFILE_HEVC_MAIN;
    D3D12_VIDEO_ENCODER_LEVELS_H264 h264_lvl = D3D12_VIDEO_ENCODER_LEVELS_H264_41;
    D3D12_VIDEO_ENCODER_LEVEL_TIER_CONSTRAINTS_HEVC hevc_lvl{};
    hevc_lvl.Level = D3D12_VIDEO_ENCODER_LEVELS_HEVC_41;
    hevc_lvl.Tier = D3D12_VIDEO_ENCODER_TIER_HEVC_MAIN;

    D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_H264 h264_cfg{};
    h264_cfg.ConfigurationFlags = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_FLAG_ENABLE_CABAC_ENCODING;
    D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC hevc_cfg{};
    hevc_cfg.MinLumaCodingUnitSize = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_8x8;
    hevc_cfg.MaxLumaCodingUnitSize = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_CUSIZE_32x32;
    hevc_cfg.MinLumaTransformUnitSize = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_4x4;
    hevc_cfg.MaxLumaTransformUnitSize = D3D12_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_32x32;
    hevc_cfg.max_transform_hierarchy_depth_inter = 1;
    hevc_cfg.max_transform_hierarchy_depth_intra = 1;

    D3D12_VIDEO_ENCODER_RATE_CONTROL_CQP cqp{};
    cqp.ConstantQP_FullIntracodedFrame = 24;
    cqp.ConstantQP_InterPredictedFrame_PrevRefOnly = 26;
    cqp.ConstantQP_InterPredictedFrame_BiDirectionalRef = 28;

    D3D12_VIDEO_ENCODER_RATE_CONTROL rc{};
    rc.Mode = D3D12_VIDEO_ENCODER_RATE_CONTROL_MODE_CQP;
    rc.ConfigParams.DataSize = sizeof(cqp);
    rc.ConfigParams.pConfiguration_CQP = &cqp;
    rc.TargetFrameRate = { 30, 1 };

    D3D12_VIDEO_ENCODER_SEQUENCE_GOP_STRUCTURE_H264 h264_gop{};
    h264_gop.GOPLength = 30;
    h264_gop.PPicturePeriod = 1;
    h264_gop.pic_order_cnt_type = 0;
    h264_gop.log2_max_frame_num_minus4 = 0;
    h264_gop.log2_max_pic_order_cnt_lsb_minus4 = 0;

    D3D12_VIDEO_ENCODER_SEQUENCE_GOP_STRUCTURE_HEVC hevc_gop{};
    hevc_gop.GOPLength = 30;
    hevc_gop.PPicturePeriod = 1;
    hevc_gop.log2_max_pic_order_cnt_lsb_minus4 = 0;

    D3D12_FEATURE_DATA_VIDEO_ENCODER_SUPPORT sup{};
    sup.NodeIndex = 0;
    sup.Codec = codec;
    sup.InputFormat = DXGI_FORMAT_NV12;
    if (!is_hevc) {
        sup.CodecConfiguration.DataSize = sizeof(h264_cfg);
        sup.CodecConfiguration.pH264Config = &h264_cfg;
        sup.CodecGopSequence.DataSize = sizeof(h264_gop);
        sup.CodecGopSequence.pH264GroupOfPictures = &h264_gop;
        sup.SuggestedProfile.DataSize = sizeof(h264_prof);
        sup.SuggestedProfile.pH264Profile = &h264_prof;
        sup.SuggestedLevel.DataSize = sizeof(h264_lvl);
        sup.SuggestedLevel.pH264LevelSetting = &h264_lvl;
    } else {
        sup.CodecConfiguration.DataSize = sizeof(hevc_cfg);
        sup.CodecConfiguration.pHEVCConfig = &hevc_cfg;
        sup.CodecGopSequence.DataSize = sizeof(hevc_gop);
        sup.CodecGopSequence.pHEVCGroupOfPictures = &hevc_gop;
        sup.SuggestedProfile.DataSize = sizeof(hevc_prof);
        sup.SuggestedProfile.pHEVCProfile = &hevc_prof;
        sup.SuggestedLevel.DataSize = sizeof(hevc_lvl);
        sup.SuggestedLevel.pHEVCLevelSetting = &hevc_lvl;
    }
    sup.MaxReferenceFramesInDPB = 1;
    sup.RateControl = rc;
    sup.SubregionFrameEncoding = D3D12_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_FULL_FRAME;
    D3D12_VIDEO_ENCODER_PICTURE_RESOLUTION_DESC res_desc = { W, H };
    D3D12_FEATURE_DATA_VIDEO_ENCODER_RESOLUTION_SUPPORT_LIMITS res_sup{};
    sup.ResolutionsListCount = 1;
    sup.pResolutionList = &res_desc;
    sup.pResolutionDependentSupport = &res_sup;

    HRESULT hr = vdev->CheckFeatureSupport(D3D12_FEATURE_VIDEO_ENCODER_SUPPORT, &sup, sizeof(sup));
    if (FAILED(hr) || !(sup.SupportFlags & D3D12_VIDEO_ENCODER_SUPPORT_FLAG_GENERAL_SUPPORT_OK)) {
        snprintf(msg, msg_sz, "CheckFeatureSupport(SUPPORT) hr=0x%lx flags=0x%x val=0x%x",
                 (unsigned long)hr, (unsigned)sup.SupportFlags, (unsigned)sup.ValidationFlags);
        return false;
    }

    /* 2. Create VideoEncoder + Heap */
    D3D12_VIDEO_ENCODER_DESC enc_desc{};
    enc_desc.NodeMask = 0;
    enc_desc.EncodeCodec = codec;
    enc_desc.InputFormat = DXGI_FORMAT_NV12;
    enc_desc.CodecConfiguration = sup.CodecConfiguration;
    enc_desc.EncodeProfile = sup.SuggestedProfile;
    enc_desc.MaxMotionEstimationPrecision = D3D12_VIDEO_ENCODER_MOTION_ESTIMATION_PRECISION_MODE_MAXIMUM;

    ID3D12VideoEncoder *enc = nullptr;
    hr = vdev->CreateVideoEncoder(&enc_desc, IID_ID3D12VideoEncoder, (void **)&enc);
    if (FAILED(hr) || !enc) {
        snprintf(msg, msg_sz, "CreateVideoEncoder hr=0x%lx", (unsigned long)hr);
        return false;
    }

    D3D12_VIDEO_ENCODER_HEAP_DESC heap_desc{};
    heap_desc.NodeMask = 0;
    heap_desc.EncodeCodec = codec;
    heap_desc.EncodeProfile = sup.SuggestedProfile;
    heap_desc.EncodeLevel = sup.SuggestedLevel;
    heap_desc.ResolutionsListCount = 1;
    heap_desc.pResolutionList = &res_desc;

    ID3D12VideoEncoderHeap *eheap = nullptr;
    hr = vdev->CreateVideoEncoderHeap(&heap_desc, IID_ID3D12VideoEncoderHeap, (void **)&eheap);
    if (FAILED(hr) || !eheap) {
        enc->Release();
        snprintf(msg, msg_sz, "CreateVideoEncoderHeap hr=0x%lx", (unsigned long)hr);
        return false;
    }

    /* 3. Create Video Encode queue, allocator, command list, fence */
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE;
    ID3D12CommandQueue *vq = nullptr;
    ID3D12CommandAllocator *alloc = nullptr;
    ID3D12VideoEncodeCommandList2 *vcl = nullptr;
    ID3D12Fence *fence = nullptr;
    hr = dev->CreateCommandQueue(&qd, IID_ID3D12CommandQueue, (void **)&vq);
    if (SUCCEEDED(hr)) hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE, IID_ID3D12CommandAllocator, (void **)&alloc);
    if (SUCCEEDED(hr)) hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE, alloc, nullptr, IID_ID3D12VideoEncodeCommandList2, (void **)&vcl);
    if (SUCCEEDED(hr)) hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_ID3D12Fence, (void **)&fence);
    if (FAILED(hr)) {
        if (fence) fence->Release();
        if (vcl) vcl->Release();
        if (alloc) alloc->Release();
        if (vq) vq->Release();
        eheap->Release();
        enc->Release();
        snprintf(msg, msg_sz, "Queue/CmdList/Fence creation failed hr=0x%lx", (unsigned long)hr);
        return false;
    }

    /* 4. Create NV12 input texture (custom/upload-copied or default + copy queue) */
    D3D12_HEAP_PROPERTIES hp_def{}; hp_def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_PROPERTIES hp_up{};  hp_up.Type  = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_HEAP_PROPERTIES hp_rb{};  hp_rb.Type  = D3D12_HEAP_TYPE_READBACK;

    D3D12_RESOURCE_DESC tex_desc{};
    tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex_desc.Width = W;
    tex_desc.Height = H;
    tex_desc.DepthOrArraySize = 1;
    tex_desc.MipLevels = 1;
    tex_desc.Format = DXGI_FORMAT_NV12;
    tex_desc.SampleDesc.Count = 1;
    tex_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    ID3D12Resource *nv12_tex = nullptr;
    hr = dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &tex_desc,
                                      D3D12_RESOURCE_STATE_COMMON, nullptr,
                                      IID_ID3D12Resource, (void **)&nv12_tex);

    auto make_buf = [&](const D3D12_HEAP_PROPERTIES &hp, uint64_t sz, D3D12_RESOURCE_STATES st) -> ID3D12Resource* {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = sz;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource *r = nullptr;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_ID3D12Resource, (void **)&r)))
            return nullptr;
        return r;
    };

    const uint64_t BS_CAP = 512 * 1024;
    ID3D12Resource *bs_def = make_buf(hp_def, BS_CAP, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE);
    ID3D12Resource *bs_buf = make_buf(hp_rb, BS_CAP, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource *meta_opaque = make_buf(hp_def, 4096, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE);
    ID3D12Resource *meta_res_def = make_buf(hp_def, 4096, D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE);
    ID3D12Resource *meta_resolved = make_buf(hp_rb, 4096, D3D12_RESOURCE_STATE_COPY_DEST);

    /* Copy queue to upload NV12 frames into DEFAULT texture */
    D3D12_COMMAND_QUEUE_DESC cqd{}; cqd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue *cq = nullptr;
    ID3D12CommandAllocator *calloc_ = nullptr;
    ID3D12GraphicsCommandList *ccl = nullptr;
    dev->CreateCommandQueue(&cqd, IID_ID3D12CommandQueue, (void **)&cq);
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_ID3D12CommandAllocator, (void **)&calloc_);
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, calloc_, nullptr, IID_ID3D12GraphicsCommandList, (void **)&ccl);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2]{};
    UINT nrows[2]{};
    UINT64 row_sz[2]{}, total_up = 0;
    dev->GetCopyableFootprints(&tex_desc, 0, 2, 0, fp, nrows, row_sz, &total_up);
    ID3D12Resource *up_buf = make_buf(hp_up, total_up, D3D12_RESOURCE_STATE_GENERIC_READ);

    D3D12_RESOURCE_DESC recon_desc = tex_desc;
    recon_desc.Flags = D3D12_RESOURCE_FLAG_VIDEO_ENCODE_REFERENCE_ONLY | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    ID3D12Resource *recon_tex[2] = {};
    for (int i = 0; i < 2; i++) {
        dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &recon_desc,
                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                     IID_ID3D12Resource, (void **)&recon_tex[i]);
    }

    HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    UINT64 fval = 0;

    bool ok = (nv12_tex && recon_tex[0] && recon_tex[1] && bs_def && bs_buf && meta_opaque && meta_res_def && meta_resolved && cq && calloc_ && ccl && up_buf);
    uint32_t bytes0 = 0, bytes1 = 0;
    uint32_t err0 = 0, err1 = 0;
    HRESULT hrClose = S_OK;
    int failFrame = -1;

    for (int f = 0; ok && f < 2; f++) {
        const auto &yp = (f == 0) ? y0 : y1;
        const auto &uvp = (f == 0) ? uv0 : uv1;
        uint8_t *um = nullptr;
        hr = up_buf->Map(0, nullptr, (void **)&um);
        if (FAILED(hr)) { ok = false; break; }
        for (uint32_t r = 0; r < H; r++)
            memcpy(um + fp[0].Offset + (size_t)r * fp[0].Footprint.RowPitch, &yp[(size_t)r * W], W);
        for (uint32_t r = 0; r < H / 2; r++)
            memcpy(um + fp[1].Offset + (size_t)r * fp[1].Footprint.RowPitch, &uvp[(size_t)r * W], W);
        up_buf->Unmap(0, nullptr);

        if (f > 0) { calloc_->Reset(); ccl->Reset(calloc_, nullptr); }
        for (UINT p = 0; p < 2; p++) {
            D3D12_TEXTURE_COPY_LOCATION dst_loc{}, src_loc{};
            dst_loc.pResource = nv12_tex;
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_loc.SubresourceIndex = p;
            src_loc.pResource = up_buf;
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint = fp[p];
            ccl->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
        }
        ccl->Close();
        ID3D12CommandList *cl_arr[1] = { ccl };
        cq->ExecuteCommandLists(1, cl_arr);
        cq->Signal(fence, ++fval);
        fence->SetEventOnCompletion(fval, ev);
        WaitForSingleObject(ev, 5000);

        if (f > 0) { alloc->Reset(); vcl->Reset(alloc); }

        D3D12_VIDEO_ENCODER_ENCODEFRAME_INPUT_ARGUMENTS in_arg{};
        in_arg.SequenceControlDesc.Flags = D3D12_VIDEO_ENCODER_SEQUENCE_CONTROL_FLAG_NONE;
        in_arg.SequenceControlDesc.RateControl = rc;
        in_arg.SequenceControlDesc.PictureTargetResolution = res_desc;
        in_arg.SequenceControlDesc.SelectedLayoutMode = D3D12_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_FULL_FRAME;

        D3D12_VIDEO_ENCODER_SEQUENCE_GOP_STRUCTURE_H264 h264_gop{};
        h264_gop.GOPLength = 30; h264_gop.PPicturePeriod = 1; h264_gop.pic_order_cnt_type = 0;
        D3D12_VIDEO_ENCODER_SEQUENCE_GOP_STRUCTURE_HEVC hevc_gop{};
        hevc_gop.GOPLength = 30; hevc_gop.PPicturePeriod = 1;

        UINT l0_ref_idx = 0;
        D3D12_VIDEO_ENCODER_REFERENCE_PICTURE_DESCRIPTOR_H264 h264_dpb{};
        h264_dpb.ReconstructedPictureResourceIndex = 0;
        h264_dpb.PictureOrderCountNumber = 0;
        h264_dpb.FrameDecodingOrderNumber = 0;

        D3D12_VIDEO_ENCODER_PICTURE_CONTROL_CODEC_DATA_H264 h264_pic{};
        h264_pic.FrameType = (f == 0) ? D3D12_VIDEO_ENCODER_FRAME_TYPE_H264_IDR_FRAME : D3D12_VIDEO_ENCODER_FRAME_TYPE_H264_P_FRAME;
        h264_pic.PictureOrderCountNumber = f * 2;
        h264_pic.FrameDecodingOrderNumber = f;
        if (f == 1) {
            h264_pic.List0ReferenceFramesCount = 1;
            h264_pic.pList0ReferenceFrames = &l0_ref_idx;
            h264_pic.ReferenceFramesReconPictureDescriptorsCount = 1;
            h264_pic.pReferenceFramesReconPictureDescriptors = &h264_dpb;
        }

        D3D12_VIDEO_ENCODER_REFERENCE_PICTURE_DESCRIPTOR_HEVC hevc_dpb{};
        hevc_dpb.ReconstructedPictureResourceIndex = 0;
        hevc_dpb.IsRefUsedByCurrentPic = TRUE;
        hevc_dpb.IsLongTermReference = FALSE;
        hevc_dpb.PictureOrderCountNumber = 0;

        D3D12_VIDEO_ENCODER_PICTURE_CONTROL_CODEC_DATA_HEVC hevc_pic{};
        hevc_pic.FrameType = (f == 0) ? D3D12_VIDEO_ENCODER_FRAME_TYPE_HEVC_IDR_FRAME : D3D12_VIDEO_ENCODER_FRAME_TYPE_HEVC_P_FRAME;
        hevc_pic.PictureOrderCountNumber = f;
        if (f == 1) {
            hevc_pic.List0ReferenceFramesCount = 1;
            hevc_pic.pList0ReferenceFrames = &l0_ref_idx;
            hevc_pic.ReferenceFramesReconPictureDescriptorsCount = 1;
            hevc_pic.pReferenceFramesReconPictureDescriptors = &hevc_dpb;
        }

        if (!is_hevc) {
            in_arg.SequenceControlDesc.CodecGopSequence.DataSize = sizeof(h264_gop);
            in_arg.SequenceControlDesc.CodecGopSequence.pH264GroupOfPictures = &h264_gop;
            in_arg.PictureControlDesc.PictureControlCodecData.DataSize = sizeof(h264_pic);
            in_arg.PictureControlDesc.PictureControlCodecData.pH264PicData = &h264_pic;
        } else {
            in_arg.SequenceControlDesc.CodecGopSequence.DataSize = sizeof(hevc_gop);
            in_arg.SequenceControlDesc.CodecGopSequence.pHEVCGroupOfPictures = &hevc_gop;
            in_arg.PictureControlDesc.PictureControlCodecData.DataSize = sizeof(hevc_pic);
            in_arg.PictureControlDesc.PictureControlCodecData.pHEVCPicData = &hevc_pic;
        }
        in_arg.PictureControlDesc.Flags = (f == 0)
            ? D3D12_VIDEO_ENCODER_PICTURE_CONTROL_FLAG_USED_AS_REFERENCE_PICTURE
            : D3D12_VIDEO_ENCODER_PICTURE_CONTROL_FLAG_NONE;
        UINT recon_sub0 = 0;
        ID3D12Resource *recon_arr[1] = { recon_tex[0] };
        if (f == 1) {
            in_arg.PictureControlDesc.ReferenceFrames.NumTexture2Ds = 1;
            in_arg.PictureControlDesc.ReferenceFrames.ppTexture2Ds = recon_arr;
            in_arg.PictureControlDesc.ReferenceFrames.pSubresources = &recon_sub0;
        }
        in_arg.pInputFrame = nv12_tex;
        in_arg.InputFrameSubresource = 0;

        D3D12_VIDEO_ENCODER_ENCODEFRAME_OUTPUT_ARGUMENTS out_arg{};
        out_arg.Bitstream.pBuffer = bs_def;
        out_arg.Bitstream.FrameStartOffset = 0;
        if (f == 0) {
            out_arg.ReconstructedPicture.pReconstructedPicture = recon_tex[0];
            out_arg.ReconstructedPicture.ReconstructedPictureSubresource = 0;
        }
        out_arg.EncoderOutputMetadata.pBuffer = meta_opaque;
        out_arg.EncoderOutputMetadata.Offset = 0;

        vcl->EncodeFrame(enc, eheap, &in_arg, &out_arg);

        D3D12_VIDEO_ENCODER_RESOLVE_METADATA_INPUT_ARGUMENTS rm_in{};
        rm_in.EncoderCodec = codec;
        rm_in.EncoderProfile = sup.SuggestedProfile;
        rm_in.EncoderInputFormat = DXGI_FORMAT_NV12;
        rm_in.EncodedPictureEffectiveResolution = res_desc;
        rm_in.HWLayoutMetadata.pBuffer = meta_opaque;
        rm_in.HWLayoutMetadata.Offset = 0;

        D3D12_VIDEO_ENCODER_RESOLVE_METADATA_OUTPUT_ARGUMENTS rm_out{};
        rm_out.ResolvedLayoutMetadata.pBuffer = meta_res_def;
        rm_out.ResolvedLayoutMetadata.Offset = 0;

        vcl->ResolveEncoderOutputMetadata(&rm_in, &rm_out);

        hrClose = vcl->Close();
        if (FAILED(hrClose)) { failFrame = f; ok = false; break; }

        ID3D12CommandList *vcl_arr[1] = { vcl };
        vq->ExecuteCommandLists(1, vcl_arr);
        vq->Signal(fence, ++fval);
        fence->SetEventOnCompletion(fval, ev);
        WaitForSingleObject(ev, 5000);

        /* Copy DEFAULT bitstream & resolved metadata into READBACK buffers via DIRECT queue */
        calloc_->Reset();
        ccl->Reset(calloc_, nullptr);
        ccl->CopyBufferRegion(meta_resolved, 0, meta_res_def, 0, 4096);
        ccl->CopyBufferRegion(bs_buf, 0, bs_def, 0, BS_CAP);
        ccl->Close();
        cq->ExecuteCommandLists(1, cl_arr);
        cq->Signal(fence, ++fval);
        fence->SetEventOnCompletion(fval, ev);
        WaitForSingleObject(ev, 5000);

        D3D12_VIDEO_ENCODER_OUTPUT_METADATA *md = nullptr;
        if (SUCCEEDED(meta_resolved->Map(0, nullptr, (void **)&md)) && md) {
            uint64_t sz = md->EncodedBitstreamWrittenBytesCount;
            uint64_t ef = md->EncodeErrorFlags;
            meta_resolved->Unmap(0, nullptr);
            if (f == 0) { bytes0 = (uint32_t)sz; err0 = (uint32_t)ef; }
            else        { bytes1 = (uint32_t)sz; err1 = (uint32_t)ef; }
            if (ef != 0 || sz < 16 || sz > BS_CAP) { ok = false; break; }

            uint8_t *bm = nullptr;
            if (SUCCEEDED(bs_buf->Map(0, nullptr, (void **)&bm)) && bm) {
                auto &dst = (f == 0) ? out_stream.frame0 : out_stream.frame1;
                dst.assign(bm, bm + sz);
                bs_buf->Unmap(0, nullptr);
            } else { ok = false; break; }
        } else { ok = false; break; }
    }

    CloseHandle(ev);
    if (up_buf) up_buf->Release();
    if (ccl) ccl->Release();
    if (calloc_) calloc_->Release();
    if (cq) cq->Release();
    if (meta_res_def) meta_res_def->Release();
    if (meta_resolved) meta_resolved->Release();
    if (meta_opaque) meta_opaque->Release();
    if (bs_def) bs_def->Release();
    if (bs_buf) bs_buf->Release();
    if (recon_tex[1]) recon_tex[1]->Release();
    if (recon_tex[0]) recon_tex[0]->Release();
    if (nv12_tex) nv12_tex->Release();
    fence->Release();
    vcl->Release();
    alloc->Release();
    vq->Release();
    eheap->Release();
    enc->Release();

    auto n0 = split_annexb(out_stream.frame0.data(), out_stream.frame0.size());
    auto n1 = split_annexb(out_stream.frame1.data(), out_stream.frame1.size());
    snprintf(msg, msg_sz, "close=0x%lx(ff=%d) f0=%uB(nalus=%zu,err=%u) f1=%uB(nalus=%zu,err=%u)",
             (unsigned long)hrClose, failFrame, bytes0, n0.size(), err0, bytes1, n1.size(), err1);
    return ok && bytes0 > 0 && bytes1 > 0 && err0 == 0 && err1 == 0 && !n0.empty() && !n1.empty();
}

/* =========================================================================
 * Part B: Vulkan VK_KHR_video_decode_queue test
 * ========================================================================= */

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties &mp,
                              uint32_t type_bits, VkMemoryPropertyFlags props) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props)
            return i;
    }
    return UINT32_MAX;
}

static bool run_vk_video_decode(VkPhysicalDevice phys, VkDevice dev, uint32_t qfam, VkQueue queue,
                                bool is_hevc, uint32_t W, uint32_t H,
                                const EncodedStream &stream,
                                const std::vector<uint8_t> &ref_y0, const std::vector<uint8_t> &ref_uv0,
                                const std::vector<uint8_t> &ref_y1, const std::vector<uint8_t> &ref_uv1,
                                char *msg, size_t msg_sz) {
    auto pfnCreateSession = (PFN_vkCreateVideoSessionKHR)vkGetDeviceProcAddr(dev, "vkCreateVideoSessionKHR");
    auto pfnDestroySession = (PFN_vkDestroyVideoSessionKHR)vkGetDeviceProcAddr(dev, "vkDestroyVideoSessionKHR");
    auto pfnCreateParams = (PFN_vkCreateVideoSessionParametersKHR)vkGetDeviceProcAddr(dev, "vkCreateVideoSessionParametersKHR");
    auto pfnDestroyParams = (PFN_vkDestroyVideoSessionParametersKHR)vkGetDeviceProcAddr(dev, "vkDestroyVideoSessionParametersKHR");
    auto pfnBeginCoding = (PFN_vkCmdBeginVideoCodingKHR)vkGetDeviceProcAddr(dev, "vkCmdBeginVideoCodingKHR");
    auto pfnEndCoding = (PFN_vkCmdEndVideoCodingKHR)vkGetDeviceProcAddr(dev, "vkCmdEndVideoCodingKHR");
    auto pfnDecodeVideo = (PFN_vkCmdDecodeVideoKHR)vkGetDeviceProcAddr(dev, "vkCmdDecodeVideoKHR");
    if (!pfnCreateSession || !pfnCreateParams || !pfnBeginCoding || !pfnDecodeVideo) {
        snprintf(msg, msg_sz, "missing VK_KHR_video_decode_queue function pointers");
        return false;
    }

    auto n0 = split_annexb(stream.frame0.data(), stream.frame0.size());
    auto n1 = split_annexb(stream.frame1.data(), stream.frame1.size());

    /* Extract parameter sets and slice NALUs */
    StdVideoH264SequenceParameterSet h264_sps{};
    StdVideoH264PictureParameterSet h264_pps{};
    StdVideoH265VideoParameterSet hevc_vps{};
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
        snprintf(msg, msg_sz, "failed to parse NALUs (sps=%d pps=%d s0=%p s1=%p)",
                 got_sps, got_pps, (void*)slice0, (void*)slice1);
        return false;
    }

    /* Profile */
    VkVideoDecodeH264ProfileInfoKHR h264_prof{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR };
    h264_prof.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_MAIN;
    h264_prof.pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR;

    VkVideoDecodeH265ProfileInfoKHR hevc_prof{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR };
    hevc_prof.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN;

    VkVideoProfileInfoKHR prof{ VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR };
    prof.pNext = is_hevc ? (void *)&hevc_prof : (void *)&h264_prof;
    prof.videoCodecOperation = is_hevc ? VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR
                                       : VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
    prof.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    prof.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    prof.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

    VkVideoProfileListInfoKHR prof_list{ VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR };
    prof_list.profileCount = 1;
    prof_list.pProfiles = &prof;

    VkExtensionProperties std_hdr{};
    if (!is_hevc) {
        strncpy(std_hdr.extensionName, VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_EXTENSION_NAME, sizeof(std_hdr.extensionName) - 1);
        std_hdr.specVersion = VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_SPEC_VERSION;
    } else {
        strncpy(std_hdr.extensionName, VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_EXTENSION_NAME, sizeof(std_hdr.extensionName) - 1);
        std_hdr.specVersion = VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_SPEC_VERSION;
    }

    VkVideoSessionCreateInfoKHR sci{ VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR };
    sci.queueFamilyIndex = qfam;
    sci.pVideoProfile = &prof;
    sci.pictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    sci.referencePictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    sci.maxCodedExtent = { (W + 15u) & ~15u, (H + 15u) & ~15u };
    sci.maxDpbSlots = 4;
    sci.maxActiveReferencePictures = 2;
    sci.pStdHeaderVersion = &std_hdr;

    VkVideoSessionKHR session = VK_NULL_HANDLE;
    VkResult vr = pfnCreateSession(dev, &sci, nullptr, &session);
    if (vr != VK_SUCCESS) {
        snprintf(msg, msg_sz, "vkCreateVideoSessionKHR failed vr=%d", vr);
        return false;
    }

    VkVideoDecodeH264SessionParametersAddInfoKHR h264_add{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR };
    h264_add.stdSPSCount = 1; h264_add.pStdSPSs = &h264_sps;
    h264_add.stdPPSCount = 1; h264_add.pStdPPSs = &h264_pps;
    VkVideoDecodeH264SessionParametersCreateInfoKHR h264_pci{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR };
    h264_pci.maxStdSPSCount = 1; h264_pci.maxStdPPSCount = 1;
    h264_pci.pParametersAddInfo = &h264_add;

    VkVideoDecodeH265SessionParametersAddInfoKHR hevc_add{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR };
    hevc_add.stdVPSCount = 1; hevc_add.pStdVPSs = &hevc_vps;
    hevc_add.stdSPSCount = 1; hevc_add.pStdSPSs = &hevc_sps;
    hevc_add.stdPPSCount = 1; hevc_add.pStdPPSs = &hevc_pps;
    VkVideoDecodeH265SessionParametersCreateInfoKHR hevc_pci{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR };
    hevc_pci.maxStdVPSCount = 1; hevc_pci.maxStdSPSCount = 1; hevc_pci.maxStdPPSCount = 1;
    hevc_pci.pParametersAddInfo = &hevc_add;

    VkVideoSessionParametersCreateInfoKHR vspci{ VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR };
    vspci.pNext = is_hevc ? (void *)&hevc_pci : (void *)&h264_pci;
    vspci.videoSession = session;

    VkVideoSessionParametersKHR params = VK_NULL_HANDLE;
    vr = pfnCreateParams(dev, &vspci, nullptr, &params);
    if (vr != VK_SUCCESS) {
        pfnDestroySession(dev, session, nullptr);
        snprintf(msg, msg_sz, "vkCreateVideoSessionParametersKHR failed vr=%d", vr);
        return false;
    }

    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);

    /* Allocate 2 NV12 DPB/output images (slot 0 = IDR, slot 1 = P) */
    VkImage imgs[2]{};
    VkDeviceMemory imems[2]{};
    VkImageView iviews[2]{};
    for (int i = 0; i < 2; i++) {
        VkImageCreateInfo ici{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ici.pNext = &prof_list;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        ici.extent = { (W + 15u) & ~15u, (H + 15u) & ~15u, 1 };
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        vkCreateImage(dev, &ici, nullptr, &imgs[i]);
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(dev, imgs[i], &mr);
        VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_mem_type(mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mai.memoryTypeIndex == UINT32_MAX)
            mai.memoryTypeIndex = find_mem_type(mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        vkAllocateMemory(dev, &mai, nullptr, &imems[i]);
        vkBindImageMemory(dev, imgs[i], imems[i], 0);
        VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vci.image = imgs[i];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCreateImageView(dev, &vci, nullptr, &iviews[i]);
    }

    /* Bitstream buffer holding slice0 at offset 0 and slice1 at offset aligned to 256 */
    VkDeviceSize s1_off = (slice0->size + 255u) & ~VkDeviceSize(255u);
    VkDeviceSize bs_size = s1_off + slice1->size + 256u;
    VkBuffer bs_buf = VK_NULL_HANDLE;
    VkDeviceMemory bs_mem = VK_NULL_HANDLE;
    VkBufferCreateInfo bci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.pNext = &prof_list;
    bci.size = bs_size;
    bci.usage = VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR;
    vkCreateBuffer(dev, &bci, nullptr, &bs_buf);
    VkMemoryRequirements bmr{};
    vkGetBufferMemoryRequirements(dev, bs_buf, &bmr);
    VkMemoryAllocateInfo bmai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    bmai.allocationSize = bmr.size;
    bmai.memoryTypeIndex = find_mem_type(mp, bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    vkAllocateMemory(dev, &bmai, nullptr, &bs_mem);
    vkBindBufferMemory(dev, bs_buf, bs_mem, 0);

    void *bptr = nullptr;
    vkMapMemory(dev, bs_mem, 0, bs_size, 0, &bptr);
    memcpy(bptr, slice0->data, slice0->size);
    memcpy((uint8_t *)bptr + s1_off, slice1->data, slice1->size);
    vkUnmapMemory(dev, bs_mem);

    /* Command pool + buffer */
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.queueFamilyIndex = qfam;
    vkCreateCommandPool(dev, &cpci, nullptr, &pool);

    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(dev, &cbai, &cb);

    VkCommandBufferBeginInfo cbbi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    vkBeginCommandBuffer(cb, &cbbi);

    VkVideoPictureResourceInfoKHR pic_res[2]{};
    for (int i = 0; i < 2; i++) {
        pic_res[i].sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
        pic_res[i].codedExtent = { (W + 15u) & ~15u, (H + 15u) & ~15u };
        pic_res[i].imageViewBinding = iviews[i];
    }

    VkVideoReferenceSlotInfoKHR begin_slots[2]{};
    for (int i = 0; i < 2; i++) {
        begin_slots[i].sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
        begin_slots[i].slotIndex = i;
        begin_slots[i].pPictureResource = &pic_res[i];
    }

    VkVideoBeginCodingInfoKHR vbci{ VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR };
    vbci.videoSession = session;
    vbci.videoSessionParameters = params;
    vbci.referenceSlotCount = 2;
    vbci.pReferenceSlots = begin_slots;
    pfnBeginCoding(cb, &vbci);

    /* Decode Frame 0 (IDR -> slot 0) and Frame 1 (P referencing slot 0 -> slot 1) */
    for (int f = 0; f < 2; f++) {
        uint32_t zero_off = 0;
        VkVideoDecodeH264PictureInfoKHR h264_pi{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR };
        StdVideoDecodeH264PictureInfo h264_std{};
        VkVideoDecodeH264DpbSlotInfoKHR h264_dpb_setup{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR };
        StdVideoDecodeH264ReferenceInfo h264_ref_setup{};
        VkVideoDecodeH264DpbSlotInfoKHR h264_dpb_ref{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR };
        StdVideoDecodeH264ReferenceInfo h264_ref0{};

        VkVideoDecodeH265PictureInfoKHR hevc_pi{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR };
        StdVideoDecodeH265PictureInfo hevc_std{};
        VkVideoDecodeH265DpbSlotInfoKHR hevc_dpb_setup{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR };
        StdVideoDecodeH265ReferenceInfo hevc_ref_setup{};
        VkVideoDecodeH265DpbSlotInfoKHR hevc_dpb_ref{ VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR };
        StdVideoDecodeH265ReferenceInfo hevc_ref0{};

        VkVideoReferenceSlotInfoKHR setup_slot{ VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR };
        setup_slot.slotIndex = f;
        setup_slot.pPictureResource = &pic_res[f];

        VkVideoReferenceSlotInfoKHR ref_slot{ VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR };
        ref_slot.slotIndex = 0;
        ref_slot.pPictureResource = &pic_res[0];

        VkVideoDecodeInfoKHR di{ VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR };
        di.srcBuffer = bs_buf;
        di.srcBufferOffset = (f == 0) ? 0 : s1_off;
        di.srcBufferRange = (f == 0) ? slice0->size : slice1->size;
        di.dstPictureResource = pic_res[f];
        di.pSetupReferenceSlot = &setup_slot;
        di.referenceSlotCount = (f == 0) ? 0u : 1u;
        di.pReferenceSlots = (f == 0) ? nullptr : &ref_slot;

        if (!is_hevc) {
            h264_std.flags.is_intra = (f == 0) ? 1u : 0u;
            h264_std.flags.is_reference = 1u;
            h264_std.seq_parameter_set_id = h264_sps.seq_parameter_set_id;
            h264_std.pic_parameter_set_id = h264_pps.pic_parameter_set_id;
            h264_std.frame_num = (uint16_t)f;
            h264_std.PicOrderCnt[0] = f * 2;
            h264_std.PicOrderCnt[1] = f * 2;
            h264_pi.pStdPictureInfo = &h264_std;
            h264_pi.sliceCount = 1;
            h264_pi.pSliceOffsets = &zero_off;
            h264_ref_setup.FrameNum = (uint16_t)f;
            h264_ref_setup.PicOrderCnt[0] = f * 2;
            h264_ref_setup.PicOrderCnt[1] = f * 2;
            h264_dpb_setup.pStdReferenceInfo = &h264_ref_setup;
            setup_slot.pNext = &h264_dpb_setup;
            h264_ref0.FrameNum = 0;
            h264_ref0.PicOrderCnt[0] = 0;
            h264_ref0.PicOrderCnt[1] = 0;
            h264_dpb_ref.pStdReferenceInfo = &h264_ref0;
            ref_slot.pNext = &h264_dpb_ref;
            di.pNext = &h264_pi;
        } else {
            hevc_std.flags.IrapPicFlag = (f == 0) ? 1u : 0u;
            hevc_std.flags.IdrPicFlag = (f == 0) ? 1u : 0u;
            hevc_std.flags.IsReference = 1u;
            hevc_std.sps_video_parameter_set_id = hevc_sps.sps_video_parameter_set_id;
            hevc_std.pps_seq_parameter_set_id = hevc_sps.sps_seq_parameter_set_id;
            hevc_std.pps_pic_parameter_set_id = hevc_pps.pps_pic_parameter_set_id;
            hevc_std.PicOrderCntVal = f;
            memset(hevc_std.RefPicSetStCurrBefore, 0xff, sizeof(hevc_std.RefPicSetStCurrBefore));
            memset(hevc_std.RefPicSetStCurrAfter, 0xff, sizeof(hevc_std.RefPicSetStCurrAfter));
            memset(hevc_std.RefPicSetLtCurr, 0xff, sizeof(hevc_std.RefPicSetLtCurr));
            if (f == 1) hevc_std.RefPicSetStCurrBefore[0] = 0;
            hevc_pi.pStdPictureInfo = &hevc_std;
            hevc_pi.sliceSegmentCount = 1;
            hevc_pi.pSliceSegmentOffsets = &zero_off;
            hevc_ref_setup.PicOrderCntVal = f;
            hevc_dpb_setup.pStdReferenceInfo = &hevc_ref_setup;
            setup_slot.pNext = &hevc_dpb_setup;
            hevc_ref0.PicOrderCntVal = 0;
            hevc_dpb_ref.pStdReferenceInfo = &hevc_ref0;
            ref_slot.pNext = &hevc_dpb_ref;
            di.pNext = &hevc_pi;
        }
        pfnDecodeVideo(cb, &di);
    }

    VkVideoEndCodingInfoKHR veci{ VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR };
    pfnEndCoding(cb, &veci);
    vkEndCommandBuffer(cb);

    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    vr = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    VkResult wr = (vr == VK_SUCCESS) ? vkQueueWaitIdle(queue) : vr;

    double mae_y0 = 999, mae_uv0 = 999, mae_y1 = 999, mae_uv1 = 999;
    if (wr == VK_SUCCESS) {
        for (int f = 0; f < 2; f++) {
            VkImageSubresource sr0{ VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0 };
            VkImageSubresource sr1{ VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0 };
            VkSubresourceLayout lay0{}, lay1{};
            vkGetImageSubresourceLayout(dev, imgs[f], &sr0, &lay0);
            vkGetImageSubresourceLayout(dev, imgs[f], &sr1, &lay1);

            uint8_t *im = nullptr;
            if (vkMapMemory(dev, imems[f], 0, VK_WHOLE_SIZE, 0, (void **)&im) == VK_SUCCESS && im) {
                double my = 999, muv = 999;
                compute_nv12_mae(W, H,
                                 (f == 0) ? ref_y0.data() : ref_y1.data(), W,
                                 (f == 0) ? ref_uv0.data() : ref_uv1.data(),
                                 im + lay0.offset, (uint32_t)lay0.rowPitch,
                                 im + lay1.offset, my, muv);
                if (f == 0) { mae_y0 = my; mae_uv0 = muv; }
                else        { mae_y1 = my; mae_uv1 = muv; }
                vkUnmapMemory(dev, imems[f]);
            }
        }
    }

    vkDestroyCommandPool(dev, pool, nullptr);
    vkDestroyBuffer(dev, bs_buf, nullptr);
    vkFreeMemory(dev, bs_mem, nullptr);
    for (int i = 0; i < 2; i++) {
        vkDestroyImageView(dev, iviews[i], nullptr);
        vkDestroyImage(dev, imgs[i], nullptr);
        vkFreeMemory(dev, imems[i], nullptr);
    }
    pfnDestroyParams(dev, params, nullptr);
    pfnDestroySession(dev, session, nullptr);

    snprintf(msg, msg_sz, "submit=%d IDR(MAE_Y=%.2f,UV=%.2f) P(MAE_Y=%.2f,UV=%.2f)",
             wr, mae_y0, mae_uv0, mae_y1, mae_uv1);
    return (wr == VK_SUCCESS) && mae_y0 < 10.0 && mae_uv0 < 10.0 && mae_y1 < 10.0 && mae_uv1 < 10.0;
}

int main() {
    printf("=== g1-video-enc-dec-test (arch=%zu-bit) ===\n", sizeof(void*) * 8);
    const uint32_t W = 640, H = 368; /* 16-aligned 640x368 for clean MB/CTB */
    std::vector<uint8_t> y0, uv0, y1, uv1;
    make_color_bars_nv12(W, H, W, y0, uv0, 0);
    make_color_bars_nv12(W, H, W, y1, uv1, 32);

    /* ---------- Part A: D3D12 ID3D12VideoEncoder ---------- */
    IDXGIFactory4 *fac = nullptr;
    CreateDXGIFactory1(IID_IDXGIFactory4, (void **)&fac);
    IDXGIAdapter1 *adp = nullptr;
    for (UINT i = 0; fac && fac->EnumAdapters1(i, &adp) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 desc{};
        adp->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        adp->Release();
        adp = nullptr;
    }

    ID3D12Device *d12 = nullptr;
    ID3D12VideoDevice3 *vdev = nullptr;
    HRESULT hr = adp ? D3D12CreateDevice(adp, D3D_FEATURE_LEVEL_11_0, IID_ID3D12Device, (void **)&d12) : E_FAIL;
    if (SUCCEEDED(hr) && d12)
        hr = d12->QueryInterface(IID_ID3D12VideoDevice3, (void **)&vdev);

    bool caps_ok = false;
    char buf[256];
    if (vdev) {
        struct { UINT NodeIndex; D3D12_VIDEO_ENCODER_CODEC Codec; BOOL IsSupported; } c264{ 0, D3D12_VIDEO_ENCODER_CODEC_H264, FALSE };
        struct { UINT NodeIndex; D3D12_VIDEO_ENCODER_CODEC Codec; BOOL IsSupported; } c265{ 0, D3D12_VIDEO_ENCODER_CODEC_HEVC, FALSE };
        HRESULT hr264 = vdev->CheckFeatureSupport(D3D12_FEATURE_VIDEO_ENCODER_CODEC, &c264, sizeof(c264));
        HRESULT hr265 = vdev->CheckFeatureSupport(D3D12_FEATURE_VIDEO_ENCODER_CODEC, &c265, sizeof(c265));
        D3D12_FEATURE_DATA_VIDEO_FEATURE_AREA_SUPPORT fas{};
        fas.NodeIndex = 0;
        HRESULT hrFas = vdev->CheckFeatureSupport(D3D12_FEATURE_VIDEO_FEATURE_AREA_SUPPORT, &fas, sizeof(fas));
        caps_ok = (SUCCEEDED(hr264) && SUCCEEDED(hr265) && c264.IsSupported && c265.IsSupported);
        snprintf(buf, sizeof(buf), "ID3D12VideoDevice3 ok, H264=%d(0x%lx) HEVC=%d(0x%lx) FAS=(d=%d,p=%d,e=%d,hr=0x%lx)",
                 c264.IsSupported, (unsigned long)hr264, c265.IsSupported, (unsigned long)hr265,
                 fas.VideoDecodeSupport, fas.VideoProcessSupport, fas.VideoEncodeSupport, (unsigned long)hrFas);
    } else {
        snprintf(buf, sizeof(buf), "D3D12VideoDevice3 unavailable hr=0x%lx", (unsigned long)hr);
    }
    check_test("T1_D3D12_VideoEncoder_Caps", caps_ok, buf);

    EncodedStream h264_stream{}, hevc_stream{};
    bool enc264_ok = false, enc265_ok = false;
    if (caps_ok) {
        enc264_ok = run_d3d12_encode_codec(d12, vdev, D3D12_VIDEO_ENCODER_CODEC_H264,
                                           W, H, y0, uv0, y1, uv1, h264_stream, buf, sizeof(buf));
        check_test("T2_D3D12_Encode_H264_IDR_P", enc264_ok, buf);

        enc265_ok = run_d3d12_encode_codec(d12, vdev, D3D12_VIDEO_ENCODER_CODEC_HEVC,
                                           W, H, y0, uv0, y1, uv1, hevc_stream, buf, sizeof(buf));
        check_test("T3_D3D12_Encode_HEVC_IDR_P", enc265_ok, buf);
    } else {
        check_test("T2_D3D12_Encode_H264_IDR_P", false, "skipped (caps failed)");
        check_test("T3_D3D12_Encode_HEVC_IDR_P", false, "skipped (caps failed)");
    }

    if (vdev) vdev->Release();
    if (d12) d12->Release();
    if (adp) adp->Release();
    if (fac) fac->Release();

    /* ---------- Part B: Vulkan VK_KHR_video_decode_queue ---------- */
    VkInstance inst = VK_NULL_HANDLE;
    uint32_t pcnt = 0;
    std::vector<VkPhysicalDevice> pdevs;
    if (load_vulkan_loader()) {
        VkApplicationInfo ai{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
        ai.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
        ici.pApplicationInfo = &ai;
        if (vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS && inst) {
            load_vulkan_instance(inst);
            vkEnumeratePhysicalDevices(inst, &pcnt, nullptr);
            pdevs.resize(pcnt);
            if (pcnt > 0) vkEnumeratePhysicalDevices(inst, &pcnt, pdevs.data());
        }
    }

    VkPhysicalDevice phys = pcnt > 0 ? pdevs[0] : VK_NULL_HANDLE;
    uint32_t vq_fam = UINT32_MAX;
    uint32_t vq_ops = 0;
    bool vk_caps_ok = false;

    if (phys) {
        uint32_t ecnt = 0;
        vkEnumerateDeviceExtensionProperties(phys, nullptr, &ecnt, nullptr);
        std::vector<VkExtensionProperties> exts(ecnt);
        vkEnumerateDeviceExtensionProperties(phys, nullptr, &ecnt, exts.data());
        bool has_vq = false, has_vdq = false, has_264 = false, has_265 = false;
        for (const auto &e : exts) {
            if (!strcmp(e.extensionName, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME)) has_vq = true;
            if (!strcmp(e.extensionName, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME)) has_vdq = true;
            if (!strcmp(e.extensionName, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME)) has_264 = true;
            if (!strcmp(e.extensionName, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME)) has_265 = true;
        }

        uint32_t qcnt = 0;
        vkGetPhysicalDeviceQueueFamilyProperties2(phys, &qcnt, nullptr);
        std::vector<VkQueueFamilyProperties2> qprops(qcnt);
        std::vector<VkQueueFamilyVideoPropertiesKHR> qvid(qcnt);
        for (uint32_t i = 0; i < qcnt; i++) {
            qvid[i] = { VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR };
            qprops[i] = { VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2, &qvid[i] };
        }
        vkGetPhysicalDeviceQueueFamilyProperties2(phys, &qcnt, qprops.data());
        for (uint32_t i = 0; i < qcnt; i++) {
            if (qprops[i].queueFamilyProperties.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) {
                vq_fam = i;
                vq_ops = qvid[i].videoCodecOperations;
                break;
            }
        }

        auto pfnGetCaps = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
        auto pfnGetFmts = (PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR)vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceVideoFormatPropertiesKHR");
        bool cap264 = false, cap265 = false, fmt_nv12 = false;
        if (pfnGetCaps && pfnGetFmts) {
            VkVideoProfileInfoKHR p264{ VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR };
            p264.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
            p264.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
            p264.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
            p264.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
            VkVideoDecodeCapabilitiesKHR dc{ VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR };
            VkVideoCapabilitiesKHR vc{ VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &dc };
            cap264 = (pfnGetCaps(phys, &p264, &vc) == VK_SUCCESS);

            VkVideoProfileInfoKHR p265 = p264;
            p265.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
            cap265 = (pfnGetCaps(phys, &p265, &vc) == VK_SUCCESS);

            VkVideoProfileListInfoKHR pl{ VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR };
            pl.profileCount = 1; pl.pProfiles = &p264;
            VkPhysicalDeviceVideoFormatInfoKHR fi{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, &pl };
            fi.imageUsage = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR;
            uint32_t fcnt = 0;
            pfnGetFmts(phys, &fi, &fcnt, nullptr);
            if (fcnt > 0) {
                std::vector<VkVideoFormatPropertiesKHR> fp(fcnt, { VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR });
                pfnGetFmts(phys, &fi, &fcnt, fp.data());
                for (const auto &f : fp)
                    if (f.format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) fmt_nv12 = true;
            }
        }
        vk_caps_ok = has_vq && has_vdq && has_264 && has_265 && (vq_fam != UINT32_MAX) && cap264 && cap265 && fmt_nv12;
        snprintf(buf, sizeof(buf), "exts=%d%d%d%d qfam=%u ops=0x%x cap264=%d cap265=%d nv12=%d",
                 has_vq, has_vdq, has_264, has_265, vq_fam, vq_ops, cap264, cap265, fmt_nv12);
    } else {
        snprintf(buf, sizeof(buf), "no Vulkan physical device");
    }
    check_test("T4_Vulkan_VideoDecode_Caps", vk_caps_ok, buf);

    if (vk_caps_ok && (enc264_ok || enc265_ok)) {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo dqci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
        dqci.queueFamilyIndex = vq_fam;
        dqci.queueCount = 1;
        dqci.pQueuePriorities = &prio;

        const char *req_exts[] = {
            VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
            VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
            VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
            VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
        };
        VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &dqci;
        dci.enabledExtensionCount = 4;
        dci.ppEnabledExtensionNames = req_exts;

        VkDevice vkdev = VK_NULL_HANDLE;
        VkResult vr = vkCreateDevice(phys, &dci, nullptr, &vkdev);
        if (vr == VK_SUCCESS && vkdev) {
            VkQueue vq = VK_NULL_HANDLE;
            vkGetDeviceQueue(vkdev, vq_fam, 0, &vq);

            bool dec264 = enc264_ok && run_vk_video_decode(phys, vkdev, vq_fam, vq, false, W, H,
                                                           h264_stream, y0, uv0, y1, uv1, buf, sizeof(buf));
            check_test("T5_Vulkan_Decode_H264_EndToEnd", dec264, enc264_ok ? buf : "skipped");
            vkDestroyDevice(vkdev, nullptr);
            vkdev = VK_NULL_HANDLE;

            /* Use a fresh VkDevice for HEVC so an H.264 failure cannot poison HEVC testing */
            if (enc265_ok && vkCreateDevice(phys, &dci, nullptr, &vkdev) == VK_SUCCESS && vkdev) {
                vkGetDeviceQueue(vkdev, vq_fam, 0, &vq);
                bool dec265 = run_vk_video_decode(phys, vkdev, vq_fam, vq, true, W, H,
                                                  hevc_stream, y0, uv0, y1, uv1, buf, sizeof(buf));
                check_test("T6_Vulkan_Decode_HEVC_EndToEnd", dec265, buf);
                vkDestroyDevice(vkdev, nullptr);
            } else {
                check_test("T6_Vulkan_Decode_HEVC_EndToEnd", false, enc265_ok ? "vkCreateDevice failed" : "skipped");
            }
        } else {
            snprintf(buf, sizeof(buf), "vkCreateDevice failed vr=%d", vr);
            check_test("T5_Vulkan_Decode_H264_EndToEnd", false, buf);
            check_test("T6_Vulkan_Decode_HEVC_EndToEnd", false, buf);
        }
    } else {
        check_test("T5_Vulkan_Decode_H264_EndToEnd", false, "skipped");
        check_test("T6_Vulkan_Decode_HEVC_EndToEnd", false, "skipped");
    }

    if (inst) vkDestroyInstance(inst, nullptr);
    printf("=== SUMMARY: %d PASS, %d FAIL ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
