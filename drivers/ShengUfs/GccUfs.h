// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualcomm SM8750 (OnePlus Pad 2 Pro / erhai) GCC & SMMU constants for NativeUfs.
// Transcribed from public Linux gcc-sm8750.c / tcsrcc-sm8750.c and verified against
// yzddmr6/onepluspad-2pro-macos (drivers/soc/ufs/Erhai.h).
// Compared to SM8550 (sheng), the GDSCs and AXI branch sit at the same offsets while
// the remaining UFS branch enables shifted by +4..+12 bytes, and apps_smmu expanded
// from 0xd0000 (832 KiB) to 0x100000 (1 MiB: 128 global pages + 128 context banks).
#ifndef NATIVE_UFS_GCC_UFS_H
#define NATIVE_UFS_GCC_UFS_H

// Physical windows from sm8750.dtsi (clock-controller@100000, ufshc@1d84000, apps_smmu@15000000).
#define GCC_BASE                       0x00100000ULL
#define UFS_HC_BASE                    0x01d84000ULL
#define UFS_HC_SIZE                    0x3000ULL

#define UFS_SMMU_BASE                  0x15000000ULL
#define UFS_SMMU_SIZE                  0x00100000U
#define UFS_STREAM_ID                  0x60U
#define UFS_IRQ_SPI                    265U

#define GCC_UFS_PHY_GDSCR              0x77004
#define GCC_UFS_MEM_PHY_GDSCR          0x9e000
#define GCC_UFS_PAGE_OFFSET            (GCC_UFS_PHY_GDSCR & ~0xfffU)

#define GCC_UFS_PHY_AXI_ENABLE         0x77018
#define GCC_UFS_PHY_AHB_ENABLE         0x77028
#define GCC_UFS_PHY_TX_SYMBOL0_ENABLE  0x7702c
#define GCC_UFS_PHY_RX_SYMBOL0_ENABLE  0x77030
#define GCC_UFS_PHY_UNIPRO_CORE_ENABLE 0x7706c
#define GCC_UFS_PHY_ICE_CORE_ENABLE    0x7707c
#define GCC_UFS_PHY_PHY_AUX_ENABLE     0x770bc
#define GCC_UFS_PHY_RX_SYMBOL1_ENABLE  0x770d8
// bus_aggr_clk: gcc_aggre_ufs_phy_axi_clk, halt/enable 0x770f0 in gcc-sm8750.c
#define GCC_AGGRE_UFS_PHY_AXI_ENABLE   0x770f0

#define GCC_UFS_BRANCH_ENABLE_BIT      0x1U

// SM8750 tcsrcc tcsr_ufs_clkref_en (sm8750.dtsi + tcsrcc-sm8750.c): 4 KiB frame 0xf205 + 0x008.
#define TCSR_UFS_CLKREF_PAGE           (0xf205ULL << 12)
#define TCSR_UFS_CLKREF_OFF            0x008U

#endif
