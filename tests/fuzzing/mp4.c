/* Harness: the MP4 reader a client opens every video message and read-aloud
 * render with (libs/ocmedia/src/ocm/mp4.c, docs/details/VIDEO-MESSAGES.md §11).
 * Whatever it accepts is consistent: every sample of either track lies inside
 * the input; and a file it refuses leaves nothing to free. */

#include "fuzz.h"
#include "ocm/mp4.h"

#define H "mp4"

int oc_fuzz_mp4(const uint8_t *data, size_t len) {
    ocm_mp4_info info;
    if (ocm_mp4_parse(data, len, &info) != 0) return 0;
    for (uint32_t i = 0; i < info.video.n_samples; i++)
        if (info.video.samples[i].offset + info.video.samples[i].size > len)
            OC_FUZZ_BROKEN(H, "a video sample accepted beyond the input");
    for (uint32_t i = 0; i < info.audio.n_samples; i++)
        if (info.audio.samples[i].offset + info.audio.samples[i].size > len)
            OC_FUZZ_BROKEN(H, "an audio sample accepted beyond the input");
    ocm_mp4_info_free(&info);
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_mp4(data, size); }
