/* Copyright (C) 2026 Andrii Shylenko
 *
 * This software is released under the MIT License.
 * See the LICENSE file in the project root for full license information.
 */

#include <string.h>
#include "cold.h"
#include "audio/bt_audio.h"
#include "audio/audio_config.h"
#include "audio/drift.h"
#include "fsl_clock.h"
#include "fsl_dmamux.h"
#include "fsl_edma.h"
#include "fsl_iomuxc.h"
#include "fsl_sai_edma.h"

#define BT_DMA_CH   3u              /* 0/1 SAI1, 2 RGB LEDs */
#define BLOCK       32u             /* frames per DMA block */
#define RING        512u
#define MAX_FILL    384u            /* above: the resampler restarts at its target */
#define PAD_CFG     0x10B0u

static edma_handle_t dma;
static sai_edma_handle_t rx;
static int32_t buf[2][BLOCK * 2];   /* DTCM: not cached, eDMA-visible */
static int16_t ring[RING * 2];
static volatile uint32_t head, tail, blocks;
static volatile int32_t peak;
static unsigned idx;
#if AUDIO_FS != BT_FS
static drift_rs_t rs;               /* BT_FS ring -> AUDIO_FS engine */
static uint32_t rs_inserts, rs_drops;
#endif

static void rx_done(I2S_Type *base, sai_edma_handle_t *h, status_t s, void *u)
{
    (void)h; (void)s; (void)u;
    const int32_t *b = buf[idx];
    for (uint32_t i = 0; i < BLOCK; i++) {
        uint32_t next = (head + 1u) % RING;
        if (next == tail) break;                         /* engine not pulling: drop */
        int16_t l = (int16_t)(b[i * 2 + 0] >> 16), r = (int16_t)(b[i * 2 + 1] >> 16);
        ring[head * 2 + 0] = l;
        ring[head * 2 + 1] = r;
        head = next;
        int32_t a = l < 0 ? -l : l;
        if (a > peak) peak = a;
    }
    blocks++;
    sai_transfer_t x = {.data = (uint8_t *)buf[idx], .dataSize = sizeof buf[0]};
    idx ^= 1u;
    (void)SAI_TransferReceiveEDMA(base, &rx, &x);
}

COLD void bt_audio_init(void)
{
#if AUDIO_FS == BT_FS
    CLOCK_SetMux(kCLOCK_Sai3Mux, 2);        /* PLL4 (set up by sai.c): 256 * 44.1 kHz */
#else
    /* The module does not resample: it sends its A2DP stream (44.1 kHz)
     * at whatever rate our clocks run. Clocked from PLL4 at 48 kHz it played
     * 48000 / 44100 = 1.088x fast. SAI3 gets the 44.1 kHz tree of the stock
     * on the otherwise unused video PLL (power.c leaves it on in 48 kHz
     * builds); bt_audio_pull resamples to AUDIO_FS. PLL5 = 24 MHz *
     * (30 + 66/625) = 722.5344 MHz, from the same crystal as PLL4, so the
     * ratio is exactly 44100 / 48000. */
    const clock_video_pll_config_t pll = {
        .loopDivider = 30, .postDivider = 1, .numerator = 66, .denominator = 625, .src = 0,
    };
    CLOCK_InitVideoPll(&pll);
    CLOCK_SetMux(kCLOCK_Sai3Mux, 1);        /* PLL5 */
#endif
    CLOCK_SetDiv(kCLOCK_Sai3PreDiv, 0);     /* /1 */
    CLOCK_SetDiv(kCLOCK_Sai3Div, 63);       /* /64 -> 11.2896 MHz = 256 * 44.1 kHz */
    IOMUXC_SetPinMux(IOMUXC_GPIO_EMC_33_SAI3_RX_DATA, 1U);
    IOMUXC_SetPinMux(IOMUXC_GPIO_EMC_38_SAI3_TX_BCLK, 1U);
    IOMUXC_SetPinMux(IOMUXC_GPIO_EMC_39_SAI3_TX_SYNC, 1U);
    IOMUXC_SetPinConfig(IOMUXC_GPIO_EMC_33_SAI3_RX_DATA, PAD_CFG);
    IOMUXC_SetPinConfig(IOMUXC_GPIO_EMC_38_SAI3_TX_BCLK, PAD_CFG);
    IOMUXC_SetPinConfig(IOMUXC_GPIO_EMC_39_SAI3_TX_SYNC, PAD_CFG);

    sai_transceiver_t cfg;
    SAI_GetClassicI2SConfig(&cfg, kSAI_WordWidth32bits, kSAI_Stereo, kSAI_Channel0Mask);
    cfg.masterSlave = kSAI_Master;
    SAI_Init(SAI3);
    SAI_TxSetConfig(SAI3, &cfg);            /* TX only generates BCLK/FS */
    SAI3->TCR3 &= ~I2S_TCR3_TCE_MASK;       /* no TX data pin */
    SAI_TxSetBitClockRate(SAI3, BT_MCLK_HZ, BT_FS, 32, 2);

    DMAMUX_SetSource(DMAMUX, BT_DMA_CH, (uint8_t)kDmaRequestMuxSai3Rx);
    DMAMUX_EnableChannel(DMAMUX, BT_DMA_CH);
    EDMA_CreateHandle(&dma, DMA0, BT_DMA_CH);
    SAI_TransferRxCreateHandleEDMA(SAI3, &rx, rx_done, NULL, &dma);
    cfg.syncMode = kSAI_ModeSync;           /* RX on the TX clocks */
    SAI_TransferRxSetConfigEDMA(SAI3, &rx, &cfg);
    SAI_RxSetBitClockRate(SAI3, BT_MCLK_HZ, BT_FS, 32, 2);
#if AUDIO_FS != BT_FS
    drift_rs_init_ratio(&rs, (float)AUDIO_FS, (float)BT_FS / (float)AUDIO_FS);
#endif
    for (unsigned i = 0; i < 2; i++) {
        sai_transfer_t x = {.data = (uint8_t *)buf[i], .dataSize = sizeof buf[0]};
        (void)SAI_TransferReceiveEDMA(SAI3, &rx, &x);
    }
    idx = 0;
    SAI_TxEnable(SAI3, true);
    SAI_RxEnable(SAI3, true);
}

#if AUDIO_FS == BT_FS
/* One clock: the ring runs at the engine rate (the stock 44.1 kHz build). */
size_t bt_audio_pull(float *l, float *r, size_t frames)
{
    size_t n = 0;
    while (n < frames && tail != head) {
        l[n] = (float)ring[tail * 2 + 0] * (1.0f / 32768.0f);
        r[n] = (float)ring[tail * 2 + 1] * (1.0f / 32768.0f);
        tail = (tail + 1u) % RING;
        n++;
    }
    /* keep latency bounded if the BT clock runs slightly fast */
    while (((head + RING - tail) % RING) > 4u * BLOCK) tail = (tail + 1u) % RING;
    return n;
}

void bt_audio_stats(uint32_t *b, uint32_t *fill, int32_t *pk, uint32_t *inserts,
                    uint32_t *drops, float *ratio)
{
    *b = blocks;
    *fill = (head + RING - tail) % RING;
    *pk = peak;
    peak = 0;
    *inserts = *drops = 0;
    *ratio = 1.0f;
}
#else
size_t bt_audio_pull(float *l, float *r, size_t frames)
{
    int16_t o[BLOCK * 2];
    size_t done = 0;
    while (done < frames) {
        size_t n = frames - done > BLOCK ? BLOCK : frames - done;
        uint32_t t = tail;                  /* only this side writes tail */
        drift_rs_pull(&rs, ring, RING, &t, head, o, n, MAX_FILL, &rs_inserts, &rs_drops);
        tail = t;
        for (size_t i = 0; i < n; i++) {
            l[done + i] = (float)o[i * 2 + 0] * (1.0f / 32768.0f);
            r[done + i] = (float)o[i * 2 + 1] * (1.0f / 32768.0f);
        }
        done += n;
    }
    return frames;
}

void bt_audio_stats(uint32_t *b, uint32_t *fill, int32_t *pk, uint32_t *inserts,
                    uint32_t *drops, float *ratio)
{
    *b = blocks;
    *fill = (head + RING - tail) % RING;
    *pk = peak;
    peak = 0;
    *inserts = rs_inserts;
    *drops = rs_drops;
    *ratio = rs.ratio;
}
#endif
