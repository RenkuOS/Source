/*
 * SPDX-License-Identifier: MIT
 *
 * GFX_8_0 Register documentation
 *
 * Copyright (C) 2014  Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN
 * AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#ifndef GFX_8_0_D_H
#define GFX_8_0_D_H

#define mmCB_COLOR_CONTROL                                                      0xa202
#define mmCB_BLEND0_CONTROL                                                     0xa1e0
#define mmCB_COLOR0_BASE                                                        0xa318
#define mmCB_COLOR0_PITCH                                                       0xa319
#define mmCB_COLOR0_SLICE                                                       0xa31a
#define mmCB_COLOR0_VIEW                                                        0xa31b
#define mmCB_COLOR0_INFO                                                        0xa31c
#define mmCB_COLOR0_ATTRIB                                                      0xa31d
#define mmCB_COLOR0_DCC_CONTROL                                                 0xa31e
#define mmCB_COLOR0_CMASK                                                       0xa31f
#define mmCB_COLOR0_CMASK_SLICE                                                 0xa320
#define mmCB_COLOR0_FMASK                                                       0xa321
#define mmCB_COLOR0_FMASK_SLICE                                                 0xa322
#define mmCB_TARGET_MASK                                                        0xa08e
#define mmCB_SHADER_MASK                                                        0xa08f
#define mmCP_RB0_BASE                                                           0x3040
#define mmCP_RB0_BASE_HI                                                        0x30b1
#define mmCP_RB0_CNTL                                                           0x3041
#define mmCP_RB0_RPTR_ADDR                                                      0x3043
#define mmCP_RB0_RPTR_ADDR_HI                                                   0x3044
#define mmCP_RB0_WPTR                                                           0x3045
#define mmCP_RB_WPTR_POLL_ADDR_LO                                               0x3046
#define mmCP_RB_WPTR_POLL_ADDR_HI                                               0x3047
#define mmCP_INT_CNTL_RING0                                                     0x306a
#define mmCP_INT_STATUS                                                         0x304a
#define mmCP_DEVICE_ID                                                          0x304b
#define mmCP_ENDIAN_SWAP                                                        0x3050
#define mmCP_RB_VMID                                                            0x3051
#define mmCP_RB_DOORBELL_CONTROL                                                0x3059
#define mmCP_MEM_SLP_CNTL                                                       0x3079
#define mmCP_MAX_CONTEXT                                                        0x30ae
#define mmCP_CPC_IC_BASE_LO                                                     0x30b9
#define mmCP_CPC_IC_BASE_HI                                                     0x30ba
#define mmCP_CPC_IC_BASE_CNTL                                                   0x30bb
#define mmCP_CPC_STATUS                                                         0x2084
#define mmCP_CPF_STATUS                                                         0x2087
#define mmCP_MEC_CNTL                                                           0x208d
#define mmSCRATCH_REG0                                                          0xc040
#define mmCP_STALLED_STAT1                                                      0x219d
#define mmCP_BUSY_STAT                                                          0x219f
#define mmCP_STAT                                                               0x21a0
#define mmCP_ME_HEADER_DUMP                                                     0x21a1
#define mmCP_PFP_HEADER_DUMP                                                    0x21a2
#define mmCP_CE_HEADER_DUMP                                                     0x21a4
#define mmCP_ME_CNTL                                                            0x21b6
#define mmCP_RB0_RPTR                                                           0x21c0
#define mmCP_RB_WPTR_DELAY                                                      0x21c1
#define mmCP_RB_WPTR_POLL_CNTL                                                  0x21c2
#define mmDB_Z_INFO                                                             0xa010
#define mmDB_STENCIL_INFO                                                       0xa011
#define mmDB_RENDER_CONTROL                                                     0xa000
#define mmDB_RENDER_OVERRIDE                                                    0xa003
#define mmDB_SHADER_CONTROL                                                     0xa203
#define mmDB_DEPTH_CONTROL                                                      0xa200
#define mmDB_STENCIL_CONTROL                                                    0xa10b
#define mmDB_DEBUG2                                                             0x260d
#define mmCC_RB_BACKEND_DISABLE                                                 0x263d
#define mmGC_USER_RB_BACKEND_DISABLE                                            0x26df
#define mmGB_ADDR_CONFIG                                                        0x263e
#define mmGB_GPU_ID                                                             0x2640
#define mmGB_TILE_MODE0                                                         0x2644
#define mmGB_MACROTILE_MODE0                                                    0x2664
#define mmGRBM_CNTL                                                             0x2000
#define mmGRBM_STATUS                                                           0x2004
#define mmGRBM_STATUS2                                                          0x2002
#define mmGRBM_STATUS_SE0                                                       0x2005
#define mmGRBM_SOFT_RESET                                                       0x2008
#define mmGRBM_GFX_INDEX                                                        0xc200
#define mmPA_CL_VTE_CNTL                                                        0xa206
#define mmPA_CL_VS_OUT_CNTL                                                     0xa207
#define mmPA_CL_CLIP_CNTL                                                       0xa204
#define mmPA_CL_GB_VERT_CLIP_ADJ                                                0xa2fa
#define mmPA_CL_GB_VERT_DISC_ADJ                                                0xa2fb
#define mmPA_CL_GB_HORZ_CLIP_ADJ                                                0xa2fc
#define mmPA_CL_GB_HORZ_DISC_ADJ                                                0xa2fd
#define mmPA_SU_VTX_CNTL                                                        0xa2f9
#define mmPA_SU_SC_MODE_CNTL                                                    0xa205
#define mmPA_SU_HARDWARE_SCREEN_OFFSET                                          0xa08d
#define mmPA_SC_AA_CONFIG                                                       0xa2f8
#define mmPA_SC_AA_MASK_X0Y0_X1Y0                                               0xa30e
#define mmPA_SC_AA_MASK_X0Y1_X1Y1                                               0xa30f
#define mmPA_SC_CLIPRECT_RULE                                                   0xa083
#define mmPA_SC_EDGERULE                                                        0xa08c
#define mmPA_SC_LINE_CNTL                                                       0xa2f7
#define mmPA_SC_MODE_CNTL_0                                                     0xa292
#define mmPA_SC_MODE_CNTL_1                                                     0xa293
#define mmPA_SC_RASTER_CONFIG                                                   0xa0d4
#define mmPA_SC_RASTER_CONFIG_1                                                 0xa0d5
#define mmPA_SC_GENERIC_SCISSOR_TL                                              0xa090
#define mmPA_SC_GENERIC_SCISSOR_BR                                              0xa091
#define mmPA_SC_SCREEN_SCISSOR_TL                                               0xa00c
#define mmPA_SC_SCREEN_SCISSOR_BR                                               0xa00d
#define mmPA_SC_WINDOW_OFFSET                                                   0xa080
#define mmPA_SC_WINDOW_SCISSOR_TL                                               0xa081
#define mmPA_SC_WINDOW_SCISSOR_BR                                               0xa082
#define mmPA_SC_VPORT_SCISSOR_0_TL                                              0xa094
#define mmPA_SC_VPORT_SCISSOR_0_BR                                              0xa095
#define mmPA_SC_VPORT_ZMIN_0                                                    0xa0b4
#define mmPA_SC_VPORT_ZMAX_0                                                    0xa0b5
#define mmPA_SC_ENHANCE                                                         0x22fc
#define mmPA_SC_FIFO_SIZE                                                       0x22f3
#define mmPA_SC_LINE_STIPPLE_STATE                                              0xc281
#define mmRLC_CNTL                                                              0xec00
#define mmRLC_STAT                                                              0xec04
#define mmRLC_MEM_SLP_CNTL                                                      0xec06
#define mmRLC_GPU_CLOCK_COUNT_LSB                                               0xec24
#define mmRLC_GPU_CLOCK_COUNT_MSB                                               0xec25
#define mmRLC_CAPTURE_GPU_CLOCK_COUNT                                           0xec26
#define mmRLC_GPM_STAT                                                          0xec40
#define mmRLC_PG_CNTL                                                           0xec43
#define mmRLC_CGCG_CGLS_CTRL                                                    0xec49
#define mmRLC_SERDES_CU_MASTER_BUSY                                             0xec61
#define mmRLC_SERDES_NONCU_MASTER_BUSY                                          0xec62
#define mmRLC_CSIB_ADDR_LO                                                      0xeca2
#define mmRLC_CSIB_ADDR_HI                                                      0xeca3
#define mmRLC_CSIB_LENGTH                                                       0xeca4
#define mmSPI_PS_INPUT_CNTL_0                                                   0xa191
#define mmSPI_VS_OUT_CONFIG                                                     0xa1b1
#define mmSPI_PS_INPUT_ENA                                                      0xa1b3
#define mmSPI_PS_INPUT_ADDR                                                     0xa1b4
#define mmSPI_PS_IN_CONTROL                                                     0xa1b6
#define mmSPI_BARYC_CNTL                                                        0xa1b8
#define mmSPI_SHADER_POS_FORMAT                                                 0xa1c3
#define mmSPI_SHADER_Z_FORMAT                                                   0xa1c4
#define mmSPI_SHADER_COL_FORMAT                                                 0xa1c5
#define mmSPI_ARB_PRIORITY                                                      0x31c0
#define mmSPI_RESOURCE_RESERVE_CU_0                                             0x31dc
#define mmSPI_RESOURCE_RESERVE_CU_1                                             0x31dd
#define mmSPI_RESOURCE_RESERVE_EN_CU_0                                          0x31e6
#define mmSPI_RESOURCE_RESERVE_EN_CU_1                                          0x31e7
#define mmCGTS_SM_CTRL_REG                                                      0xf000
#define mmSPI_SHADER_PGM_LO_PS                                                  0x2c08
#define mmSPI_SHADER_PGM_HI_PS                                                  0x2c09
#define mmSPI_SHADER_PGM_RSRC1_PS                                               0x2c0a
#define mmSPI_SHADER_PGM_RSRC2_PS                                               0x2c0b
#define mmSPI_SHADER_PGM_RSRC3_PS                                               0x2c07
#define mmSPI_SHADER_USER_DATA_PS_0                                             0x2c0c
#define mmSPI_SHADER_PGM_LO_VS                                                  0x2c48
#define mmSPI_SHADER_PGM_HI_VS                                                  0x2c49
#define mmSPI_SHADER_PGM_RSRC1_VS                                               0x2c4a
#define mmSPI_SHADER_PGM_RSRC2_VS                                               0x2c4b
#define mmSPI_SHADER_PGM_RSRC3_VS                                               0x2c46
#define mmSPI_SHADER_LATE_ALLOC_VS                                              0x2c47
#define mmSPI_SHADER_USER_DATA_VS_0                                             0x2c4c
#define mmSQ_CMD                                                                0x237b
#define mmSH_MEM_BASES                                                          0x230a
#define mmSH_MEM_APE1_BASE                                                      0x230b
#define mmSH_MEM_APE1_LIMIT                                                     0x230c
#define mmSH_MEM_CONFIG                                                         0x230d
#define mmTCC_CTRL                                                              0x2b80
#define mmTCC_EXE_DISABLE                                                       0x2b84
#define mmTA_CNTL_AUX                                                           0x2542
#define mmSH_STATIC_MEM_CONFIG                                                  0x2581
#define mmTCP_CHAN_STEER_LO                                                     0x2b03
#define mmTCP_ADDR_CONFIG                                                       0x2b05
#define mmVGT_PRIMITIVE_TYPE                                                    0xc242
#define mmVGT_PRIMITIVEID_EN                                                    0xa2a1
#define mmVGT_VTX_CNT_EN                                                        0xa2ae
#define mmVGT_REUSE_OFF                                                         0xa2ad
#define mmVGT_MAX_VTX_INDX                                                      0xa100
#define mmVGT_MIN_VTX_INDX                                                      0xa101
#define mmVGT_INDX_OFFSET                                                       0xa102
#define mmVGT_MULTI_PRIM_IB_RESET_EN                                            0xa2a5
#define mmCC_GC_SHADER_ARRAY_CONFIG                                             0x226f
#define mmGC_USER_SHADER_ARRAY_CONFIG                                           0x2270
#define mmVGT_GS_MODE                                                           0xa290
#define mmVGT_STRMOUT_CONFIG                                                    0xa2e5
#define mmVGT_SHADER_STAGES_EN                                                  0xa2d5
#define mmVGT_LS_HS_CONFIG                                                      0xa2d6
#define mmIA_MULTI_VGT_PARAM                                                    0xa2aa

#endif /* GFX_8_0_D_H */
