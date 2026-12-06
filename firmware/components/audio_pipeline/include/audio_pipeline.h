#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* One packet handed to a local sink: the START marker, each 60 ms Opus frame,
 * then the END marker (flags VOICE_BLE_FLAG_START / VOICE_BLE_FLAG_END,
 * len 0 and data NULL on the markers). */
typedef struct {
    uint16_t stream_id;
    uint32_t seq;
    uint32_t timestamp_ms;
    uint8_t flags;
    uint16_t len;
    const uint8_t *data;
} audio_pipeline_packet_t;

typedef struct {
    uint32_t packets;       /* Opus frames given to the sink */
    uint32_t bytes;         /* their payload bytes */
    uint32_t duration_ms;   /* START to END marker */
    uint32_t read_errors;
    uint32_t encode_errors;
    uint32_t sink_errors;
    uint32_t dropped;       /* frames lost because the queue stayed full */
    uint32_t peak;          /* highest absolute PCM sample, 0..32768 */
} audio_pipeline_stats_t;

/* Runs on the pipeline's tx task, in order, never concurrently. */
typedef esp_err_t (*audio_pipeline_sink_t)(const audio_pipeline_packet_t *pkt, void *ctx);
/* Runs on the tx task once the microphone is closed; copy `stats` if needed. */
typedef void (*audio_pipeline_done_t)(const audio_pipeline_stats_t *stats, void *ctx);

esp_err_t audio_pipeline_init(void);
/* Host capture: packets go to the BLE link, the oldest dropped when it lags. */
esp_err_t audio_pipeline_start(uint16_t stream_id, uint32_t initial_seq);
/* Local capture, no host involved: every packet goes to `sink`, nothing is
 * dropped while the sink keeps up, and `done` reports the totals. */
esp_err_t audio_pipeline_start_local(uint16_t stream_id, audio_pipeline_sink_t sink,
                                     audio_pipeline_done_t done, void *ctx);
esp_err_t audio_pipeline_stop(bool wait_for_exit);
bool audio_pipeline_is_running(void);
uint16_t audio_pipeline_stream_id(void);
uint32_t audio_pipeline_next_seq(void);
