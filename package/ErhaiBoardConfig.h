// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 2 Pro (erhai / OPD2413, Qualcomm SM8750) hardware constants for iPadOS 27.0.1 (24A446).
// Single source of truth mirrored against board.toml, dts/erhai.dts, and drivers/ShengUfs/GccUfs.h.
#ifndef ERHAI_BOARD_CONFIG_H
#define ERHAI_BOARD_CONFIG_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
namespace erhai {
#endif

// Board & SoC identity
#define ERHAI_BOARD_NAME                "erhai"
#define ERHAI_PRODUCT_NAME              "OnePlus Pad 2 Pro"
#define ERHAI_SOC_NAME                  "Snapdragon 8 Elite"
#define ERHAI_SOC_ID                    618U
#define ERHAI_CPU_PAGE_BYTES            4096U
#define ERHAI_CPU_COUNT                 8U
#define ERHAI_E_CLUSTER_CORES           6U
#define ERHAI_P_CLUSTER_CORES           2U
#define ERHAI_TIMEBASE_HZ               19200000U

// UEFI & reserved physical memory regions (erhai.dts / firmware-pins.toml)
#define ERHAI_UEFI_FD_BASE              0x00000000A7100000ULL
#define ERHAI_UEFI_FD_SIZE              0x0000000000300000ULL
#define ERHAI_SPLASH_BASE               0x00000000FC800000ULL
#define ERHAI_SPLASH_SIZE               0x0000000002B00000ULL
#define ERHAI_RAMOOPS_BASE              0x0000000AFFF00000ULL
#define ERHAI_RAMOOPS_SIZE              0x0000000000100000ULL
#define ERHAI_GUNYAH_HYP_BASE           0x0000000080000000ULL
#define ERHAI_GUNYAH_HYP_SIZE           0x0000000001200000ULL

// GICv3 interrupt controller (sm8750.dtsi)
#define ERHAI_GICD_BASE                 0x0000000016000000ULL
#define ERHAI_GICD_SIZE                 0x0000000000010000ULL
#define ERHAI_GICR_BASE                 0x0000000016080000ULL
#define ERHAI_GICR_SIZE                 0x0000000000200000ULL
#define ERHAI_GICR_STRIDE               0x0000000000040000ULL

// UFS & apps_smmu (SM8750 1 MiB SMMU window; stream 0x60; SPI 265)
#define ERHAI_UFS_HC_BASE               0x0000000001D84000ULL
#define ERHAI_UFS_HC_SIZE               0x0000000000003000ULL
#define ERHAI_APPS_SMMU_BASE            0x0000000015000000ULL
#define ERHAI_APPS_SMMU_SIZE            0x0000000000100000ULL
#define ERHAI_UFS_STREAM_ID             0x60U
#define ERHAI_UFS_SPI                   265U

// 512 GB OPD2413 LUN 0 GPT geometry (4096B logical sectors)
#define ERHAI_LBA_BYTES                 4096ULL
#define ERHAI_DISK_SECTORS_512G         124196864ULL
#define ERHAI_LAST_USABLE_LBA_512G      124196858ULL
#define ERHAI_OPD2413_SUPER_LAST_LBA    3617585ULL
#define ERHAI_OPD2413_USERDATA_FIRST    3617586ULL
#define ERHAI_OPD2409_SUPER_LAST_LBA    3643623ULL
#define ERHAI_OPD2415_SUPER_LAST_LBA    3228633ULL

// Adreno 830 GPU & NativeMetal-A830 ABI v2 contract
#define ERHAI_GPU_CHIP_ID               0x44050001U
#define ERHAI_GPU_BASE                  0x0000000003D00000ULL
#define ERHAI_GPU_SIZE                  0x0000000000040000ULL
#define ERHAI_GMU_BASE                  0x0000000003D37000ULL
#define ERHAI_GMU_SIZE                  0x0000000000068000ULL
#define ERHAI_GPU_SMMU_BASE             0x0000000003DA0000ULL
#define ERHAI_GPU_SMMU_SIZE             0x0000000000040000ULL
#define ERHAI_GPU_GMEM_BASE             0x0000000004000000ULL
#define ERHAI_GPU_GMEM_BYTES            0x0000000000C00000ULL
#define ERHAI_NATIVEMETAL_OPEN_TYPE     0x4147U
#define ERHAI_NATIVEMETAL_STAT_MAGIC    0x53544154U /* 'STAT' */

// CSOT XN242 dual-DSI panel & KTZ8868 dual backlight
#define ERHAI_PANEL_WIDTH               3392U
#define ERHAI_PANEL_HEIGHT              2400U
#define ERHAI_PANEL_WIDTH_MM            274U
#define ERHAI_PANEL_HEIGHT_MM           193U
#define ERHAI_PANEL_PPI                 315U
#define ERHAI_PANEL_REFRESH_HZ          120U
#define ERHAI_PANEL_RESET_GPIO          98U
#define ERHAI_PANEL_VSP_GPIO            111U
#define ERHAI_PANEL_VSN_GPIO            14U
#define ERHAI_BACKLIGHT_I2C_ADDR        0x11U
#define ERHAI_BACKLIGHT_MAX_LEVEL       2047U
#define ERHAI_BACKLIGHT_DEFAULT_LEVEL   913U

// Novatek NT36536 SPI4 touch & CPS8601 stylus charger
#define ERHAI_TOUCH_SPI_BUS             4U
#define ERHAI_TOUCH_IRQ_GPIO            162U
#define ERHAI_STYLUS_CHARGER_I2C_ADDR   0x41U
#define ERHAI_STYLUS_CHARGER_IRQ_GPIO   172U

// Pogo keyboard cover (UART 0x880000, wrapper 0x8c0000, SPI 373, SMMU SID 0x423)
#define ERHAI_POGO_UART_BASE            0x0000000000880000ULL
#define ERHAI_POGO_WRAPPER_BASE         0x00000000008C0000ULL
#define ERHAI_POGO_UART_SPI             373U
#define ERHAI_POGO_SMMU_SID             0x423U
#define ERHAI_POGO_BAUD                 921600U
#define ERHAI_POGO_TOUCHPAD_X_MAX       2764U
#define ERHAI_POGO_TOUCHPAD_Y_MAX       1630U
#define ERHAI_HALL_LID_GPIO             97U

// WCN7860 Wi-Fi 7 + Bluetooth
#define ERHAI_WIFI_WLAN_EN_GPIO         16U
#define ERHAI_WIFI_PERST_GPIO           102U
#define ERHAI_WIFI_CLKREQ_GPIO          103U
#define ERHAI_WIFI_WAKE_GPIO            104U

// AudioReach ADSP + 6x AW88261 speaker amplifiers + WCD9390 capture
#define ERHAI_ADSP_IMAGE_BASE           0x000000009EE00000ULL
#define ERHAI_ADSP_IMAGE_SIZE           0x0000000005080000ULL
#define ERHAI_AUDIO_SAMPLE_RATE_HZ      48000U
#define ERHAI_AUDIO_AMP_COUNT           6U
#define ERHAI_AUDIO_ACOUSTIC_ID         2029U

// Physical buttons (PMIC PON KPDPWR/RESIN + PM8550 GPIO6)
#define ERHAI_PON_PPID                  0x013U
#define ERHAI_PON_POWER_BIT             0x80U
#define ERHAI_PON_VOL_UP_BIT            0x40U
#define ERHAI_GPIO_PPID                 0x18DU
#define ERHAI_GPIO_VOL_DOWN_BIT         0x01U

// Charging & USB-C SBU mux
#define ERHAI_CHARGE_PUMP_I2C_ADDR      0x6FU
#define ERHAI_CHARGE_PUMP_IRQ_GPIO      163U
#define ERHAI_USBSS_SBU_I2C_ADDR        0x0EU
#define ERHAI_FIXED_PD_MV               9000U
#define ERHAI_FIXED_PD_MAX_INPUT_UA     3000000U
#define ERHAI_UCSI_CONNECTOR            1U

#ifdef __cplusplus
} // namespace erhai
#endif

#endif // ERHAI_BOARD_CONFIG_H
