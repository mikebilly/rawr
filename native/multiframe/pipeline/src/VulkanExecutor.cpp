#include <rawr/raw_gpu_pipeline/VulkanExecutor.h>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string>

#include "mf_noise_estimate_prod.h"
#include "mf_noise_estimate_trace.h"
#include "mf_hdrp_prepare_prod.h"
#include "mf_hdrp_prepare_trace.h"
#include "mf_hdrp_hot_pixel_prod.h"
#include "mf_hdrp_hot_pixel_trace.h"
#include "mf_hdrp_avg_pool_prod.h"
#include "mf_hdrp_avg_pool_trace.h"
#include "mf_hdrp_blur_prod.h"
#include "mf_hdrp_blur_trace.h"
#include "mf_hdrp_upsample_align_prod.h"
#include "mf_hdrp_upsample_align_trace.h"
#include "mf_hdrp_correct_upsampling_prod.h"
#include "mf_hdrp_correct_upsampling_trace.h"
#include "mf_hdrp_tile_diff_prod.h"
#include "mf_hdrp_tile_diff_trace.h"
#include "mf_hdrp_best_tile_prod.h"
#include "mf_hdrp_best_tile_trace.h"
#include "mf_hdrp_finalize_prod.h"
#include "mf_hdrp_finalize_trace.h"
#include "mf_hdrq_to_rgba_prod.h"
#include "mf_hdrq_to_rgba_trace.h"
#include "mf_hdrq_warp_rgba_prod.h"
#include "mf_hdrq_warp_rgba_trace.h"
#include "mf_hdrq_rms_prod.h"
#include "mf_hdrq_rms_trace.h"
#include "mf_hdrq_mismatch_prod.h"
#include "mf_hdrq_mismatch_trace.h"
#include "mf_hdrq_region_mean_prod.h"
#include "mf_hdrq_region_mean_trace.h"
#include "mf_hdrq_mismatch_norm_prod.h"
#include "mf_hdrq_mismatch_norm_trace.h"
#include "mf_hdrq_seed_dft_prod.h"
#include "mf_hdrq_seed_dft_trace.h"
#ifdef RAWR_HDRB  // Rawr 17U fork: HDR+ Bracketed (Steve's v26 patch)
#include "HdrBracketShaderIncludes.inc"
#endif
#include "mf_hdrq_forward_dft_prod.h"
#include "mf_hdrq_forward_dft_trace.h"
#include "mf_hdrq_merge_prod.h"
#include "mf_hdrq_merge_trace.h"
#include "mf_hdrq_deconvolute_prod.h"
#include "mf_hdrq_deconvolute_trace.h"
#include "mf_hdrq_backward_dft_prod.h"
#include "mf_hdrq_backward_dft_trace.h"
#include "mf_hdrq_border_prod.h"
#include "mf_hdrq_border_trace.h"
#include "mf_hdrq_accumulate_prod.h"
#include "mf_hdrq_accumulate_trace.h"
#include "mf_hdrq_shift_table_prod.h"
#include "mf_hdrq_shift_table_trace.h"
#include "mf_rx_frame_prep_prod.h"
#include "mf_rx_pyramid_prod.h"
#include "mf_rx_kernel_blur_prod.h"
#include "mf_rx_kernel_cov_prod.h"
#include "mf_rx_qinv_debug_prod.h"
#include "mf_rx_rcd_bound_prod.h"
#include "mf_rx_ref_tiles_prod.h"
#include "mf_rx_cand_select_prod.h"
#include "mf_rx_block_match_prod.h"
#include "mf_rx_block_match_r1_prod.h"
#include "mf_rx_block_match_r4_prod.h"
#include "mf_rx_lk_prod.h"
#include "mf_rx_lk_fine_prod.h"
#include "mf_rx_fill_prod.h"
#include "mf_rx_robust_prod.h"
#include "mf_rx_robust_shadow_prod.h"
#include "mf_rx_accumulate_prod.h"
#include "mf_rx_accumulate_shadow_prod.h"
#include "mf_rx_finalize_prod.h"
#include "mf_rx_rcd_direction_prod.h"
#include "mf_rx_rcd_green_prod.h"
#include "mf_rx_rcd_diagonal_prod.h"
#include "mf_rx_rcd_green_sites_prod.h"
#include "mf_rx_rcd_export_prod.h"
#include "mf_rx_even_prod.h"
#include "mf_rx_fb_flags_prod.h"
#include "mf_rx_fit_prod.h"
#include "mf_rx_moving_prod.h"
#include "mf_rx_accumulate_lean_prod.h"
#include "mf_rx_cand_select_lean_prod.h"
#include "mf_rx_accumulate_lean_fit_prod.h"
#include "mf_rx_accumulate_fit_uniform_black_prod.h"
#include "mf_rx_fit_motion_prod.h"
#include "mf_rx_merged_cfa_prod.h"
#include "mf_rx_hot_detect_prod.h"
#include "mf_rx_hot_conceal_prod.h"
namespace rawr::raw_gpu_pipeline {
namespace {
struct B {
    uint32_t n;
    VkDescriptorType t;
};
struct Spec {
    const char* name;
    const unsigned char* prod;
    size_t prodN;
    const unsigned char* trace;
    size_t traceN;
    std::vector<B> b;
};
const std::vector<B> kRobustImages = {
    {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
    {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
    {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {8, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
    {9, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}};
const std::vector<B> kAccumulateImages = {
    {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
    {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
    {8, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {9, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {10, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {11, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
    {12, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {13, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {14, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {15, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
};
const std::array<Spec, static_cast<size_t>(ShaderId::Count)> specs{{{"noise_estimate",
                                   mf_noise_estimate_prod_spv,
                                   mf_noise_estimate_prod_spv_size,
                                   mf_noise_estimate_trace_spv,
                                   mf_noise_estimate_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
                                    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
                                    {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}}},
                                  {"hdrp_prepare",
                                   mf_hdrp_prepare_prod_spv,
                                   mf_hdrp_prepare_prod_spv_size,
                                   mf_hdrp_prepare_trace_spv,
                                   mf_hdrp_prepare_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrp_hot_pixel",
                                   mf_hdrp_hot_pixel_prod_spv,
                                   mf_hdrp_hot_pixel_prod_spv_size,
                                   mf_hdrp_hot_pixel_trace_spv,
                                   mf_hdrp_hot_pixel_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}}},
                                  {"hdrp_avg_pool",
                                   mf_hdrp_avg_pool_prod_spv,
                                   mf_hdrp_avg_pool_prod_spv_size,
                                   mf_hdrp_avg_pool_trace_spv,
                                   mf_hdrp_avg_pool_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrp_blur",
                                   mf_hdrp_blur_prod_spv,
                                   mf_hdrp_blur_prod_spv_size,
                                   mf_hdrp_blur_trace_spv,
                                   mf_hdrp_blur_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrp_upsample_align",
                                   mf_hdrp_upsample_align_prod_spv,
                                   mf_hdrp_upsample_align_prod_spv_size,
                                   mf_hdrp_upsample_align_trace_spv,
                                   mf_hdrp_upsample_align_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}}},
                                  {"hdrp_correct_upsampling",
                                   mf_hdrp_correct_upsampling_prod_spv,
                                   mf_hdrp_correct_upsampling_prod_spv_size,
                                   mf_hdrp_correct_upsampling_trace_spv,
                                   mf_hdrp_correct_upsampling_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}}},
                                  {"hdrp_tile_diff",
                                   mf_hdrp_tile_diff_prod_spv,
                                   mf_hdrp_tile_diff_prod_spv_size,
                                   mf_hdrp_tile_diff_trace_spv,
                                   mf_hdrp_tile_diff_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}}},
                                  {"hdrp_best_tile",
                                   mf_hdrp_best_tile_prod_spv,
                                   mf_hdrp_best_tile_prod_spv_size,
                                   mf_hdrp_best_tile_trace_spv,
                                   mf_hdrp_best_tile_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}}},
                                  {"hdrp_finalize",
                                   mf_hdrp_finalize_prod_spv,
                                   mf_hdrp_finalize_prod_spv_size,
                                   mf_hdrp_finalize_trace_spv,
                                   mf_hdrp_finalize_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrq_to_rgba",
                                   mf_hdrq_to_rgba_prod_spv,
                                   mf_hdrq_to_rgba_prod_spv_size,
                                   mf_hdrq_to_rgba_trace_spv,
                                   mf_hdrq_to_rgba_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrq_warp_rgba",
                                   mf_hdrq_warp_rgba_prod_spv,
                                   mf_hdrq_warp_rgba_prod_spv_size,
                                   mf_hdrq_warp_rgba_trace_spv,
                                   mf_hdrq_warp_rgba_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}}},
                                  {"hdrq_rms",
                                   mf_hdrq_rms_prod_spv,
                                   mf_hdrq_rms_prod_spv_size,
                                   mf_hdrq_rms_trace_spv,
                                   mf_hdrq_rms_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrq_mismatch",
                                   mf_hdrq_mismatch_prod_spv,
                                   mf_hdrq_mismatch_prod_spv_size,
                                   mf_hdrq_mismatch_trace_spv,
                                   mf_hdrq_mismatch_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrq_region_mean",
                                   mf_hdrq_region_mean_prod_spv,
                                   mf_hdrq_region_mean_prod_spv_size,
                                   mf_hdrq_region_mean_trace_spv,
                                   mf_hdrq_region_mean_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}}},
                                  {"hdrq_mismatch_norm",
                                   mf_hdrq_mismatch_norm_prod_spv,
                                   mf_hdrq_mismatch_norm_prod_spv_size,
                                   mf_hdrq_mismatch_norm_trace_spv,
                                   mf_hdrq_mismatch_norm_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrq_forward_dft",
                                   mf_hdrq_forward_dft_prod_spv,
                                   mf_hdrq_forward_dft_prod_spv_size,
                                   mf_hdrq_forward_dft_trace_spv,
                                   mf_hdrq_forward_dft_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrq_merge",
                                   mf_hdrq_merge_prod_spv,
                                   mf_hdrq_merge_prod_spv_size,
                                   mf_hdrq_merge_trace_spv,
                                   mf_hdrq_merge_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrq_deconvolute",
                                   mf_hdrq_deconvolute_prod_spv,
                                   mf_hdrq_deconvolute_prod_spv_size,
                                   mf_hdrq_deconvolute_trace_spv,
                                   mf_hdrq_deconvolute_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrq_backward_dft",
                                   mf_hdrq_backward_dft_prod_spv,
                                   mf_hdrq_backward_dft_prod_spv_size,
                                   mf_hdrq_backward_dft_trace_spv,
                                   mf_hdrq_backward_dft_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrq_border",
                                   mf_hdrq_border_prod_spv,
                                   mf_hdrq_border_prod_spv_size,
                                   mf_hdrq_border_trace_spv,
                                   mf_hdrq_border_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrq_accumulate",
                                   mf_hdrq_accumulate_prod_spv,
                                   mf_hdrq_accumulate_prod_spv_size,
                                   mf_hdrq_accumulate_trace_spv,
                                   mf_hdrq_accumulate_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"hdrq_shift_table",
                                   mf_hdrq_shift_table_prod_spv,
                                   mf_hdrq_shift_table_prod_spv_size,
                                   mf_hdrq_shift_table_trace_spv,
                                   mf_hdrq_shift_table_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}}},
                                  {"hdrq_seed_dft",
                                   mf_hdrq_seed_dft_prod_spv,
                                   mf_hdrq_seed_dft_prod_spv_size,
                                   mf_hdrq_seed_dft_trace_spv,
                                   mf_hdrq_seed_dft_trace_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
#ifdef RAWR_HDRB
#include "HdrBracketShaderSpecs.inc"
#endif
                                  {"rx_frame_prep", mf_rx_frame_prep_prod_spv, mf_rx_frame_prep_prod_spv_size, mf_rx_frame_prep_prod_spv, mf_rx_frame_prep_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_pyramid", mf_rx_pyramid_prod_spv, mf_rx_pyramid_prod_spv_size, mf_rx_pyramid_prod_spv, mf_rx_pyramid_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_kernel_blur", mf_rx_kernel_blur_prod_spv, mf_rx_kernel_blur_prod_spv_size, mf_rx_kernel_blur_prod_spv, mf_rx_kernel_blur_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_kernel_cov", mf_rx_kernel_cov_prod_spv, mf_rx_kernel_cov_prod_spv_size, mf_rx_kernel_cov_prod_spv, mf_rx_kernel_cov_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_qinv_debug", mf_rx_qinv_debug_prod_spv, mf_rx_qinv_debug_prod_spv_size, mf_rx_qinv_debug_prod_spv, mf_rx_qinv_debug_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_rcd_bound", mf_rx_rcd_bound_prod_spv, mf_rx_rcd_bound_prod_spv_size, mf_rx_rcd_bound_prod_spv, mf_rx_rcd_bound_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_ref_tiles", mf_rx_ref_tiles_prod_spv, mf_rx_ref_tiles_prod_spv_size, mf_rx_ref_tiles_prod_spv, mf_rx_ref_tiles_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_cand_select", mf_rx_cand_select_prod_spv, mf_rx_cand_select_prod_spv_size, mf_rx_cand_select_prod_spv, mf_rx_cand_select_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_block_match", mf_rx_block_match_prod_spv, mf_rx_block_match_prod_spv_size, mf_rx_block_match_prod_spv, mf_rx_block_match_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_block_match_r1", mf_rx_block_match_r1_prod_spv, mf_rx_block_match_r1_prod_spv_size, mf_rx_block_match_r1_prod_spv, mf_rx_block_match_r1_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_block_match_r4", mf_rx_block_match_r4_prod_spv, mf_rx_block_match_r4_prod_spv_size, mf_rx_block_match_r4_prod_spv, mf_rx_block_match_r4_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_lk", mf_rx_lk_prod_spv, mf_rx_lk_prod_spv_size, mf_rx_lk_prod_spv, mf_rx_lk_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_lk_fine", mf_rx_lk_fine_prod_spv, mf_rx_lk_fine_prod_spv_size, mf_rx_lk_fine_prod_spv, mf_rx_lk_fine_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_fill", mf_rx_fill_prod_spv, mf_rx_fill_prod_spv_size, mf_rx_fill_prod_spv, mf_rx_fill_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_robust", mf_rx_robust_prod_spv, mf_rx_robust_prod_spv_size, mf_rx_robust_prod_spv, mf_rx_robust_prod_spv_size,
                                   kRobustImages},
                                  {"rx_accumulate", mf_rx_accumulate_prod_spv, mf_rx_accumulate_prod_spv_size, mf_rx_accumulate_prod_spv, mf_rx_accumulate_prod_spv_size,
                                   kAccumulateImages},
                                  {"rx_finalize", mf_rx_finalize_prod_spv, mf_rx_finalize_prod_spv_size, mf_rx_finalize_prod_spv, mf_rx_finalize_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {8, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {9, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {10, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {11, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {12, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_rcd_direction", mf_rx_rcd_direction_prod_spv, mf_rx_rcd_direction_prod_spv_size, mf_rx_rcd_direction_prod_spv, mf_rx_rcd_direction_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_rcd_green", mf_rx_rcd_green_prod_spv, mf_rx_rcd_green_prod_spv_size, mf_rx_rcd_green_prod_spv, mf_rx_rcd_green_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_rcd_diagonal", mf_rx_rcd_diagonal_prod_spv, mf_rx_rcd_diagonal_prod_spv_size, mf_rx_rcd_diagonal_prod_spv, mf_rx_rcd_diagonal_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_rcd_green_sites", mf_rx_rcd_green_sites_prod_spv, mf_rx_rcd_green_sites_prod_spv_size, mf_rx_rcd_green_sites_prod_spv, mf_rx_rcd_green_sites_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_rcd_export", mf_rx_rcd_export_prod_spv, mf_rx_rcd_export_prod_spv_size, mf_rx_rcd_export_prod_spv, mf_rx_rcd_export_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_even", mf_rx_even_prod_spv, mf_rx_even_prod_spv_size, mf_rx_even_prod_spv, mf_rx_even_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_fb_flags", mf_rx_fb_flags_prod_spv, mf_rx_fb_flags_prod_spv_size, mf_rx_fb_flags_prod_spv, mf_rx_fb_flags_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_fit", mf_rx_fit_prod_spv, mf_rx_fit_prod_spv_size, mf_rx_fit_prod_spv, mf_rx_fit_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_moving", mf_rx_moving_prod_spv, mf_rx_moving_prod_spv_size, mf_rx_moving_prod_spv, mf_rx_moving_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_accumulate_lean", mf_rx_accumulate_lean_prod_spv, mf_rx_accumulate_lean_prod_spv_size, mf_rx_accumulate_lean_prod_spv, mf_rx_accumulate_lean_prod_spv_size,
                                   kAccumulateImages},
                                  {"rx_cand_select_lean", mf_rx_cand_select_lean_prod_spv, mf_rx_cand_select_lean_prod_spv_size, mf_rx_cand_select_lean_prod_spv, mf_rx_cand_select_lean_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_accumulate_lean_fit", mf_rx_accumulate_lean_fit_prod_spv, mf_rx_accumulate_lean_fit_prod_spv_size, mf_rx_accumulate_lean_fit_prod_spv, mf_rx_accumulate_lean_fit_prod_spv_size,
                                   kAccumulateImages},
                                  {"rx_fit_motion", mf_rx_fit_motion_prod_spv, mf_rx_fit_motion_prod_spv_size, mf_rx_fit_motion_prod_spv, mf_rx_fit_motion_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_merged_cfa", mf_rx_merged_cfa_prod_spv, mf_rx_merged_cfa_prod_spv_size, mf_rx_merged_cfa_prod_spv, mf_rx_merged_cfa_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {8, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {9, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {10, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {11, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {12, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}},
                                  {"rx_accumulate_fit_uniform_black", mf_rx_accumulate_fit_uniform_black_prod_spv, mf_rx_accumulate_fit_uniform_black_prod_spv_size, mf_rx_accumulate_fit_uniform_black_prod_spv, mf_rx_accumulate_fit_uniform_black_prod_spv_size,
                                   kAccumulateImages},
                                  {"rx_robust_shadow", mf_rx_robust_shadow_prod_spv, mf_rx_robust_shadow_prod_spv_size,
                                   mf_rx_robust_shadow_prod_spv, mf_rx_robust_shadow_prod_spv_size, kRobustImages},
                                  {"rx_accumulate_shadow", mf_rx_accumulate_shadow_prod_spv, mf_rx_accumulate_shadow_prod_spv_size,
                                   mf_rx_accumulate_shadow_prod_spv, mf_rx_accumulate_shadow_prod_spv_size, kAccumulateImages},
                                  // Rawr 17U fork: hot pixels of long-exposure bursts (NIGHT).
                                  {"rx_hot_detect", mf_rx_hot_detect_prod_spv, mf_rx_hot_detect_prod_spv_size,
                                   mf_rx_hot_detect_prod_spv, mf_rx_hot_detect_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
                                    {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}}},
                                  {"rx_hot_conceal", mf_rx_hot_conceal_prod_spv, mf_rx_hot_conceal_prod_spv_size,
                                   mf_rx_hot_conceal_prod_spv, mf_rx_hot_conceal_prod_spv_size,
                                   {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}}}}};
void ck(VkResult r, const char* w) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::string(w) + " VkResult=" + std::to_string(r));
}
VkShaderModule sm(VkDevice d, const unsigned char* p, size_t n) {
    VkShaderModuleCreateInfo c{};
    c.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    c.codeSize = n;
    c.pCode = reinterpret_cast<const uint32_t*>(p);
    VkShaderModule m = VK_NULL_HANDLE;
    ck(vkCreateShaderModule(d, &c, nullptr, &m), "mf shader module");
    return m;
}
constexpr uint32_t kSetsPerProgram = 1024;   // one set per dispatch of a program in one chunk (Rexture grain pass: 4 per strip)
VkDescriptorPool makeDescriptorPool(VkDevice d, const std::vector<VkDescriptorPoolSize>& sizes) {
    VkDescriptorPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.flags = 0;
    pci.maxSets = kSetsPerProgram;
    pci.poolSizeCount = uint32_t(sizes.size());
    pci.pPoolSizes = sizes.data();
    VkDescriptorPool pool = VK_NULL_HANDLE;
    ck(vkCreateDescriptorPool(d, &pci, nullptr, &pool), "mf descriptor pool");
    return pool;
}
VkPipeline makePipeline(VkDevice device, VkPipelineLayout layout, const unsigned char* code, size_t size) {
    auto module = sm(device, code, size);
    VkPipelineShaderStageCreateInfo stage{};
    stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = module;
    stage.pName = "main";
    VkComputePipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    info.stage = stage;
    info.layout = layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    auto result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    vkDestroyShaderModule(device, module, nullptr);
    ck(result, "mf compute pipeline");
    return pipeline;
}
}  // namespace
void VulkanExecutor::initialize(VkDevice d, bool wantTrace) {
    reset();
    if (!d) throw std::invalid_argument("multiframe executor: null device");
    // specs[] is indexed positionally by ShaderId: a misordered entry silently
    // binds the wrong pipeline. Verify the full order on every initialize.
    static constexpr const char* kOrder[] = {
        "noise_estimate",     "hdrp_prepare", "hdrp_hot_pixel", "hdrp_avg_pool", "hdrp_blur", "hdrp_upsample_align", "hdrp_correct_upsampling", "hdrp_tile_diff", "hdrp_best_tile", "hdrp_finalize",
        "hdrq_to_rgba", "hdrq_warp_rgba", "hdrq_rms", "hdrq_mismatch", "hdrq_region_mean", "hdrq_mismatch_norm", "hdrq_forward_dft", "hdrq_merge", "hdrq_deconvolute", "hdrq_backward_dft", "hdrq_border", "hdrq_accumulate", "hdrq_shift_table",
        "hdrq_seed_dft",
#ifdef RAWR_HDRB
#include "HdrBracketShaderNames.inc"
#endif
        "rx_frame_prep",
        "rx_pyramid",
        "rx_kernel_blur",
        "rx_kernel_cov",
        "rx_qinv_debug",
        "rx_rcd_bound",
        "rx_ref_tiles",
        "rx_cand_select",
        "rx_block_match",
        "rx_block_match_r1",
        "rx_block_match_r4",
        "rx_lk",
        "rx_lk_fine",
        "rx_fill",
        "rx_robust",
        "rx_accumulate",
        "rx_finalize",
        "rx_rcd_direction",
        "rx_rcd_green",
        "rx_rcd_diagonal",
        "rx_rcd_green_sites",
        "rx_rcd_export",
        "rx_even",
        "rx_fb_flags",
        "rx_fit",
        "rx_moving",
        "rx_accumulate_lean",
        "rx_cand_select_lean",
        "rx_accumulate_lean_fit",
        "rx_fit_motion",
        "rx_merged_cfa",
        "rx_accumulate_fit_uniform_black",
        "rx_robust_shadow",
        "rx_accumulate_shadow",
        "rx_hot_detect",
        "rx_hot_conceal",
    };
    static_assert(sizeof(kOrder) / sizeof(kOrder[0]) == static_cast<size_t>(ShaderId::Count),
                  "executor spec order table out of sync with ShaderId");
    if (specs.size() != static_cast<size_t>(ShaderId::Count))
        throw std::logic_error("multiframe executor: spec count out of sync with ShaderId");
    for (size_t i = 0; i < specs.size(); ++i)
        if (std::string(specs[i].name) != kOrder[i])
            throw std::logic_error(std::string("multiframe executor: spec/enum order mismatch at ") +
                                   std::to_string(i));
    device_ = d;
    trace_ = wantTrace;
    for (size_t i = 0; i < specs.size(); ++i) {
        const auto& s = specs[i];
        auto& p = programs_[i];
        std::vector<VkDescriptorSetLayoutBinding> bs;
        for (auto b : s.b) bs.push_back({b.n, b.t, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        if (wantTrace) bs.push_back({31, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        VkDescriptorSetLayoutCreateInfo dc{};
        dc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dc.bindingCount = uint32_t(bs.size());
        dc.pBindings = bs.data();
        ck(vkCreateDescriptorSetLayout(d, &dc, nullptr, &p.dsl), "mf descriptor layout");
        VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 128};
        VkPipelineLayoutCreateInfo lc{};
        lc.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        lc.setLayoutCount = 1;
        lc.pSetLayouts = &p.dsl;
        lc.pushConstantRangeCount = 1;
        lc.pPushConstantRanges = &pr;
        ck(vkCreatePipelineLayout(d, &lc, nullptr, &p.layout), "mf pipeline layout");
        // Warm the common uniform-black fit. Compile the per-phase fit and experimental shadow variants on demand.
        const auto shader = static_cast<ShaderId>(i);
        if (shader != ShaderId::RxAccumulateLeanFit && shader != ShaderId::RxRobustShadow && shader != ShaderId::RxAccumulateShadow)
            p.prod = makePipeline(d, p.layout, s.prod, s.prodN);
        if (wantTrace) p.trace = makePipeline(d, p.layout, s.trace, s.traceN);
        std::vector<VkDescriptorPoolSize> ps;
        uint32_t ni = 0, nb = 0;
        for (auto b : s.b) (b.t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? ni : nb)++;
        if (wantTrace) nb++;
        if (ni) ps.push_back({VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, ni});
        if (nb) ps.push_back({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nb});
        for (auto& q : ps) q.descriptorCount *= kSetsPerProgram;
        p.poolSizes = std::move(ps);
        p.pools[0] = makeDescriptorPool(d, p.poolSizes);
    }
}
void VulkanExecutor::record(VkCommandBuffer cmd, ShaderId id, const DispatchBindings& in, const void* push,
                            uint32_t pushN, uint32_t gx, uint32_t gy, uint32_t gz, const TraceTarget* tr) {
    if (!device_ || !cmd || !gx || !gy || !gz || pushN > 128 || (pushN && !push))
        throw std::invalid_argument("multiframe executor: invalid dispatch");
    size_t i = static_cast<size_t>(id);
    if (i >= specs.size()) throw std::invalid_argument("multiframe executor: invalid shader");
    const auto& s = specs[i];
    auto& p = programs_[i];
    bool useTrace = tr && tr->buffer;
    if (useTrace && !trace_) throw std::logic_error("multiframe executor: trace pipeline not initialized");
    for (const auto expected : s.b) {
        uint32_t count = 0;
        for (const auto& x : in.images)
            if (x.binding == expected.n) {
                if (expected.t != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                    throw std::invalid_argument("multiframe executor: descriptor type mismatch");
                ++count;
            }
        for (const auto& x : in.buffers)
            if (x.binding == expected.n) {
                if (expected.t != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
                    throw std::invalid_argument("multiframe executor: descriptor type mismatch");
                ++count;
            }
        if (count != 1) throw std::invalid_argument("multiframe executor: missing/duplicate required binding");
    }
    for (const auto& x : in.images) {
        bool known = false;
        for (const auto e : s.b) known |= e.n == x.binding;
        if (!known) throw std::invalid_argument("multiframe executor: unexpected image binding");
    }
    for (const auto& x : in.buffers) {
        bool known = false;
        for (const auto e : s.b) known |= e.n == x.binding;
        if (!known) throw std::invalid_argument("multiframe executor: unexpected buffer binding");
    }
    if (!useTrace && !p.prod) p.prod = makePipeline(device_, p.layout, s.prod, s.prodN);
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = p.pools[batchSlot_];
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &p.dsl;
    ck(vkAllocateDescriptorSets(device_, &ai, &set), "mf transient descriptor set");
    std::vector<VkDescriptorImageInfo> ii;
    std::vector<VkDescriptorBufferInfo> bi;
    std::vector<VkWriteDescriptorSet> w;
    ii.reserve(in.images.size());
    bi.reserve(in.buffers.size() + 1);
    w.reserve(in.images.size() + in.buffers.size() + 1);
    for (auto x : in.images) {
        ii.push_back({VK_NULL_HANDLE, x.view, x.layout});
        VkWriteDescriptorSet z{};
        z.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        z.dstSet = set;
        z.dstBinding = x.binding;
        z.descriptorCount = 1;
        z.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        z.pImageInfo = &ii.back();
        w.push_back(z);
    }
    for (auto x : in.buffers) {
        bi.push_back({x.buffer, x.offset, x.range});
        VkWriteDescriptorSet z{};
        z.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        z.dstSet = set;
        z.dstBinding = x.binding;
        z.descriptorCount = 1;
        z.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        z.pBufferInfo = &bi.back();
        w.push_back(z);
    }
    if (useTrace) {
        bi.push_back({tr->buffer, 0, tr->range});
        VkWriteDescriptorSet z{};
        z.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        z.dstSet = set;
        z.dstBinding = 31;
        z.descriptorCount = 1;
        z.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        z.pBufferInfo = &bi.back();
        w.push_back(z);
    }
    vkUpdateDescriptorSets(device_, uint32_t(w.size()), w.data(), 0, nullptr);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, useTrace ? p.trace : p.prod);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, 1, &set, 0, nullptr);
    if (pushN) vkCmdPushConstants(cmd, p.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, pushN, push);
    vkCmdDispatch(cmd, gx, gy, gz);
}
void VulkanExecutor::beginBatch(std::uint32_t slot) {
    if (!device_) throw std::logic_error("multiframe executor: not initialized");
    if (slot >= kBatchSlots) throw std::invalid_argument("multiframe executor: invalid batch slot");
    for (auto& p : programs_) {
        if (!p.pools[0]) continue;   // not initialized
        if (!p.pools[slot]) p.pools[slot] = makeDescriptorPool(device_, p.poolSizes);
        else ck(vkResetDescriptorPool(device_, p.pools[slot], 0), "mf reset descriptor pool");
    }
    batchSlot_ = slot;
}
void computeWriteBarrier(VkCommandBuffer c) {
    VkMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0,
                         nullptr, 0, nullptr);
}
void VulkanExecutor::reset() noexcept {
    if (device_)
        for (auto& p : programs_) {
            for (auto pool : p.pools)
                if (pool) vkDestroyDescriptorPool(device_, pool, nullptr);
            if (p.trace) vkDestroyPipeline(device_, p.trace, nullptr);
            if (p.prod) vkDestroyPipeline(device_, p.prod, nullptr);
            if (p.layout) vkDestroyPipelineLayout(device_, p.layout, nullptr);
            if (p.dsl) vkDestroyDescriptorSetLayout(device_, p.dsl, nullptr);
            p = {};
        }
    device_ = VK_NULL_HANDLE;
    trace_ = false;
    batchSlot_ = 0;
}
}  // namespace rawr::raw_gpu_pipeline
