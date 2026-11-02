/* Copyright (C) 2026 Andrii Shylenko
 *
 * This software is released under the MIT License.
 * See the LICENSE file in the project root for full license information.
 */

#ifndef FB200_BT_AUDIO_H
#define FB200_BT_AUDIO_H
#include <stddef.h>
#include <stdint.h>
/* Bluetooth audio in: the module sends I2S to SAI3 (pads GPIO_EMC_33 RX data,
 * EMC_38 BCLK, EMC_39 frame sync; no MCLK). Like the stock the MCU is the
 * I2S master at 44.1 kHz, 2 x 32-bit slots, RX synchronous to TX
 * (docs/AUDIO_PATH.md). The module plays its stream at our clock without
 * resampling, so SAI3 stays at 44.1 kHz in every build and bt_audio_pull
 * resamples to AUDIO_FS (audio/drift.h drift_rs). The stock mixes it as
 * BT * master * 1.3 into the output and adds it to the USB capture. */
#define BT_FS 44100u
#define BT_MCLK_HZ (256u * BT_FS)
void bt_audio_init(void);
size_t bt_audio_pull(float *l, float *r, size_t frames);   /* 48 kHz: always `frames` (silence at the start) */
void bt_audio_stats(uint32_t *blocks, uint32_t *fill, int32_t *peak, uint32_t *inserts,
                    uint32_t *drops, float *ratio);
#endif
