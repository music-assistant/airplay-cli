#include <stdbool.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cross_log.h"
#include "artwork.h"
#include "ap2_bplist.h"
#include "ap2_client.h"
#include "ap2_mrp_sync.h"
#include "ap2_plist.h"

#include "mrp_jpeg_fixture.h"

static log_level test_log_level = lSILENCE;
log_level *loglevel = &test_log_level;

#define CHECK(condition) do {                                                \
    if (!(condition)) {                                                      \
        fprintf(stderr, "%s:%d: check failed: %s\n",                         \
                __FILE__, __LINE__, #condition);                             \
        return false;                                                        \
    }                                                                        \
} while (0)

static bool bytes_contain(const uint8_t *data, size_t data_len,
                          const void *needle, size_t needle_len)
{
    if (!data || !needle || needle_len == 0 || needle_len > data_len)
        return false;
    for (size_t i = 0; i <= data_len - needle_len; i++) {
        if (memcmp(data + i, needle, needle_len) == 0) return true;
    }
    return false;
}

static bool bytes_contain_string(const uint8_t *data, size_t data_len,
                                 const char *needle)
{
    return bytes_contain(data, data_len, needle, strlen(needle));
}

/* Offset of the first occurrence of `needle` in `data`, or -1. */
static long bytes_offset(const uint8_t *data, size_t data_len,
                         const void *needle, size_t needle_len)
{
    for (size_t i = 0; needle_len > 0 && i + needle_len <= data_len; i++) {
        if (memcmp(data + i, needle, needle_len) == 0) return (long)i;
    }
    return -1;
}

/* A bplist real object: marker 0x23 then the big-endian IEEE-754 double. */
static bool bplist_contains_real(const uint8_t *data, size_t len, double value)
{
    uint8_t needle[9] = {0x23};
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    for (int i = 0; i < 8; i++)
        needle[1 + i] = (uint8_t)(bits >> (56 - 8 * i));
    return bytes_contain(data, len, needle, sizeof(needle));
}

static size_t jpeg_marker_offset(const uint8_t *data, size_t len,
                                 uint8_t marker)
{
    for (size_t i = 0; i + 1 < len; i++) {
        if (data[i] == 0xFF && data[i + 1] == marker) return i;
    }
    return len;
}

static uint8_t *make_padded_jpeg(size_t target_size)
{
    if (target_size < sizeof(k_baseline_jpeg) + 4) return NULL;
    uint8_t *out = malloc(target_size);
    if (!out) return NULL;

    memcpy(out, k_baseline_jpeg, 2);
    size_t off = 2;
    size_t remaining = target_size - sizeof(k_baseline_jpeg);
    while (remaining > 0) {
        if (remaining < 4) {
            free(out);
            return NULL;
        }
        size_t total = remaining > 65537 ? 65537 : remaining;
        size_t tail = remaining - total;
        if (tail > 0 && tail < 4) total -= 4 - tail;
        uint16_t segment_len = (uint16_t)(total - 2);
        out[off++] = 0xFF;
        out[off++] = 0xFE;
        out[off++] = (uint8_t)(segment_len >> 8);
        out[off++] = (uint8_t)segment_len;
        memset(out + off, 'M', total - 4);
        off += total - 4;
        remaining -= total;
    }
    memcpy(out + off, k_baseline_jpeg + 2, sizeof(k_baseline_jpeg) - 2);
    off += sizeof(k_baseline_jpeg) - 2;
    if (off != target_size) {
        free(out);
        return NULL;
    }
    return out;
}

static bool write_all(int fd, const uint8_t *data, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t written = write(fd, data + off, len - off);
        if (written <= 0) return false;
        off += (size_t)written;
    }
    return true;
}

static bool test_local_file_boundary(void)
{
    char path[] = "/tmp/cliairplay-mrp-artwork-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    CHECK(write_all(fd, k_baseline_jpeg, sizeof(k_baseline_jpeg)));
    CHECK(close(fd) == 0);

    uint8_t *loaded = NULL;
    size_t loaded_len = 0;
    char content_type[32];
    char error[160];
    CHECK(artwork_load(path, &loaded, &loaded_len, content_type,
                       error, sizeof(error)));
    CHECK(unlink(path) == 0);
    CHECK(loaded_len == sizeof(k_baseline_jpeg));
    CHECK(memcmp(loaded, k_baseline_jpeg, loaded_len) == 0);
    CHECK(strcmp(content_type, "image/jpeg") == 0);
    free(loaded);

    char invalid_path[] = "/tmp/cliairplay-invalid-artwork-XXXXXX";
    fd = mkstemp(invalid_path);
    CHECK(fd >= 0);
    static const uint8_t invalid[] = "not an image";
    CHECK(write_all(fd, invalid, sizeof(invalid) - 1));
    CHECK(close(fd) == 0);
    CHECK(!artwork_load(invalid_path, &loaded, &loaded_len, content_type,
                        error, sizeof(error)));
    CHECK(unlink(invalid_path) == 0);
    return true;
}

static bool test_mrp_probe_boundary(void)
{
    ap2_mrp_artwork_info_t info;
    CHECK(ap2_mrp_probe_artwork(
              "image/jpeg", k_baseline_jpeg, sizeof(k_baseline_jpeg), &info) ==
          AP2_MRP_ARTWORK_ACCEPTED);
    CHECK(info.bytes == sizeof(k_baseline_jpeg));
    CHECK(info.width == 1 && info.height == 1 && info.sof_marker == 0xC0);

    CHECK(ap2_mrp_probe_artwork(
              "image/png", k_baseline_jpeg, sizeof(k_baseline_jpeg), &info) ==
          AP2_MRP_ARTWORK_UNSUPPORTED_TYPE);
    CHECK(ap2_mrp_probe_artwork(
              "image/jpeg", k_baseline_jpeg, sizeof(k_baseline_jpeg) - 1,
              &info) == AP2_MRP_ARTWORK_INVALID_JPEG_ENVELOPE);

    static const uint8_t minimal[] = {
        0xFF, 0xD8, 0x01, 0x02, 0x03, 0xFF, 0xD9,
    };
    CHECK(ap2_mrp_probe_artwork(
              "image/jpeg", minimal, sizeof(minimal), &info) ==
          AP2_MRP_ARTWORK_ACCEPTED);
    CHECK(info.sof_marker == 0 && info.width == 0 && info.height == 0);

    static const uint8_t empty_tables[] = {
        0xFF, 0xD8,
        0xFF, 0xFE, 0x00, 0x07, 'f', 'a', 'k', 'e', '!',
        0xFF, 0xDB, 0x00, 0x02,
        0xFF, 0xC4, 0x00, 0x02,
        0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x01, 0x00, 0x01,
        0x01, 0x01, 0x11, 0x00,
        0xFF, 0xDA, 0x00, 0x08, 0x01, 0x01, 0x00, 0x00, 0x3F, 0x00,
        0x01, 0xFF, 0xD9,
    };
    CHECK(sizeof(empty_tables) == 45);
    CHECK(ap2_mrp_probe_artwork(
              "image/jpeg", empty_tables, sizeof(empty_tables), &info) ==
          AP2_MRP_ARTWORK_ACCEPTED);

    uint8_t changed[sizeof(k_baseline_jpeg)];
    memcpy(changed, k_baseline_jpeg, sizeof(changed));
    size_t sof = jpeg_marker_offset(changed, sizeof(changed), 0xC0);
    CHECK(sof + 11 < sizeof(changed));
    changed[sof + 1] = 0xC1;
    CHECK(ap2_mrp_probe_artwork(
              "image/jpeg", changed, sizeof(changed), &info) ==
          AP2_MRP_ARTWORK_ACCEPTED);
    CHECK(info.sof_marker == 0xC1);

    memcpy(changed, k_baseline_jpeg, sizeof(changed));
    changed[sof + 1] = 0xC2;
    changed[sof + 7] = 0x02;
    changed[sof + 8] = 0x59;
    CHECK(ap2_mrp_probe_artwork(
              "image/jpeg", changed, sizeof(changed), &info) ==
          AP2_MRP_ARTWORK_ACCEPTED);
    CHECK(info.progressive && info.width == 601);

    static const size_t matrix_sizes[] = {
        44032, 61440, 65535, 65536, 66560, 102400, 153600,
    };
    for (size_t i = 0; i < sizeof(matrix_sizes) / sizeof(matrix_sizes[0]); i++) {
        uint8_t *matrix_jpeg = make_padded_jpeg(matrix_sizes[i]);
        CHECK(matrix_jpeg != NULL);
        CHECK(ap2_mrp_probe_artwork(
                  "image/jpeg", matrix_jpeg, matrix_sizes[i], &info) ==
              AP2_MRP_ARTWORK_ACCEPTED);
        CHECK(info.bytes == matrix_sizes[i]);
        free(matrix_jpeg);
    }

    uint8_t *oversize =
        calloc(AP2_MRP_ARTWORK_STAGING_MAX_BYTES + 1, 1);
    CHECK(oversize != NULL);
    memcpy(oversize, k_baseline_jpeg, sizeof(k_baseline_jpeg));
    CHECK(ap2_mrp_probe_artwork(
              "image/jpeg", oversize,
              AP2_MRP_ARTWORK_STAGING_MAX_BYTES + 1, &info) ==
          AP2_MRP_ARTWORK_STAGING_LIMIT);
    free(oversize);
    return true;
}

static bool test_decoder_valid_profile_fixtures(void)
{
    static const struct {
        const char *path;
        uint8_t sof_marker;
        uint8_t precision;
    } cases[] = {
        {"tests/fixtures/sof1-8bit-dqt16.jpg", 0xC1, 8},
        {"tests/fixtures/sof1-12bit.jpg", 0xC1, 12},
        {"tests/fixtures/sof2-12bit.jpg", 0xC2, 12},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint8_t *data = NULL;
        size_t size = 0;
        char content_type[32];
        char error[160];
        CHECK(artwork_load(
            cases[i].path, &data, &size, content_type, error, sizeof(error)));
        ap2_mrp_artwork_info_t info;
        CHECK(ap2_mrp_probe_artwork(
                  content_type, data, size, &info) ==
              AP2_MRP_ARTWORK_ACCEPTED);
        CHECK(info.sof_marker == cases[i].sof_marker);
        CHECK(info.precision == cases[i].precision);
        if (i == 0) {
            static const uint8_t dqt16[] = {0xFF, 0xDB, 0x00, 0x83, 0x10};
            CHECK(bytes_contain(data, size, dqt16, sizeof(dqt16)));
        }
        free(data);
    }
    puts("Decoder-valid SOF1/12-bit/16-bit-DQT probes passed");
    return true;
}

static bool test_nowplaying_command_payload(void)
{
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "Test sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    CHECK(mrp != NULL);
    CHECK(ap2_mrp_set_metadata(mrp, "Title", "Artist", "Album", 180000,
                               "item-1"));
    CHECK(ap2_mrp_set_progress(mrp, 15000, 180000, true));

    ap2_mrp_artwork_info_t info;
    CHECK(ap2_mrp_set_artwork(mrp, "image/jpeg", k_baseline_jpeg,
                              (int)sizeof(k_baseline_jpeg), &info));

    uint8_t *first = NULL;
    int first_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &first, &first_len));
    CHECK(first_len > (int)sizeof(k_baseline_jpeg));
    CHECK(memcmp(first, "bplist00", 8) == 0);
    CHECK(bytes_contain_string(first, (size_t)first_len,
                               "updateMRNowPlayingInfo"));
    CHECK(bytes_contain_string(
        first, (size_t)first_len,
        "kMRMediaRemoteNowPlayingInfoArtworkIdentifier"));
    CHECK(bytes_contain_string(
        first, (size_t)first_len,
        "kMRMediaRemoteNowPlayingInfoArtworkMIMEType"));
    CHECK(bytes_contain_string(
        first, (size_t)first_len,
        "kMRMediaRemoteNowPlayingInfoArtworkData"));
    CHECK(bytes_contain(first, (size_t)first_len,
                        k_baseline_jpeg, sizeof(k_baseline_jpeg)));

    /* The npi-text bridge replaces the receiver's whole now-playing info on
     * every push, so the artwork bytes must ride every build (tvOS drops the
     * art on any push that carries only the identifier). */
    uint8_t *again = NULL;
    int again_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &again, &again_len));
    CHECK(bytes_contain_string(
        again, (size_t)again_len,
        "kMRMediaRemoteNowPlayingInfoArtworkData"));
    CHECK(bytes_contain(again, (size_t)again_len,
                        k_baseline_jpeg, sizeof(k_baseline_jpeg)));
    free(again);

    /* Re-sending the identical image is a no-op that keeps the identifier. */
    CHECK(ap2_mrp_set_artwork(mrp, "image/jpeg", k_baseline_jpeg,
                              (int)sizeof(k_baseline_jpeg), &info));
    CHECK(info.result == AP2_MRP_ARTWORK_UNCHANGED);

    /* Re-sending the same track keeps the UniqueIdentifier (a fresh uid on a
     * redundant metadata push would read as a new item and orphan the art). */
    uint64_t uid_first = 0;
    CHECK(ap2_bplist_find_uint(
        first, (size_t)first_len,
        "kMRMediaRemoteNowPlayingInfoUniqueIdentifier", &uid_first));
    CHECK(uid_first != 0);
    CHECK(ap2_mrp_set_metadata(mrp, "Title", "Artist", "Album", 180000,
                               "item-1"));
    uint8_t *stable = NULL;
    int stable_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &stable, &stable_len));
    uint64_t uid_stable = 0;
    CHECK(ap2_bplist_find_uint(
        stable, (size_t)stable_len,
        "kMRMediaRemoteNowPlayingInfoUniqueIdentifier", &uid_stable));
    CHECK(uid_stable == uid_first);
    CHECK(bytes_contain_string(
        stable, (size_t)stable_len,
        "kMRMediaRemoteNowPlayingInfoArtworkData"));
    free(stable);

    /* Tag refinement: the text tuple changes but the item id does not (the
     * server's library enrichment can settle after playback starts). The
     * item — uid and retained artwork — must stay, with the new strings. */
    CHECK(ap2_mrp_set_metadata(mrp, "Title (remastered)", "Artist", "Album",
                               180000, "item-1"));
    uint8_t *refined = NULL;
    int refined_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &refined, &refined_len));
    uint64_t uid_refined = 0;
    CHECK(ap2_bplist_find_uint(
        refined, (size_t)refined_len,
        "kMRMediaRemoteNowPlayingInfoUniqueIdentifier", &uid_refined));
    CHECK(uid_refined == uid_first);
    CHECK(bytes_contain_string(refined, (size_t)refined_len,
                               "Title (remastered)"));
    CHECK(bytes_contain_string(
        refined, (size_t)refined_len,
        "kMRMediaRemoteNowPlayingInfoArtworkData"));
    free(refined);

    /* A pure timeline correction (seek) is a mergePolicy-"update" push with
     * only the timeline fields: no "replace" and no artwork keys (a replace
     * without the bytes drops the receiver's art; one with the bytes makes
     * it visibly re-render the cover), and no duration or item identity
     * either — a changing total or a re-asserted identity re-lays-out the
     * receiver's Now Playing screen. */
    CHECK(ap2_mrp_set_progress(mrp, 120000, 180000, true));
    uint8_t *progress_cmd = NULL;
    int progress_cmd_len = 0;
    CHECK(ap2_mrp_build_nowplaying_progress_command(
        mrp, &progress_cmd, &progress_cmd_len));
    CHECK(bytes_contain_string(progress_cmd, (size_t)progress_cmd_len,
                               "kMRMediaRemoteNowPlayingInfoElapsedTime"));
    CHECK(!bytes_contain_string(progress_cmd, (size_t)progress_cmd_len,
                                "replace"));
    CHECK(!bytes_contain_string(progress_cmd, (size_t)progress_cmd_len,
                                "kMRMediaRemoteNowPlayingInfoArtwork"));
    CHECK(!bytes_contain_string(progress_cmd, (size_t)progress_cmd_len,
                                "kMRMediaRemoteNowPlayingInfoDuration"));
    CHECK(!bytes_contain_string(
        progress_cmd, (size_t)progress_cmd_len,
        "kMRMediaRemoteNowPlayingInfoUniqueIdentifier"));
    free(progress_cmd);

    /* A real track change (new item id) mints a new uid and drops the stale
     * artwork; the caller stages the new track's art right after. */
    CHECK(ap2_mrp_set_metadata(mrp, "Other Title", "Artist", "Album", 200000,
                               "item-2"));
    uint8_t *changed = NULL;
    int changed_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &changed, &changed_len));
    uint64_t uid_changed = 0;
    CHECK(ap2_bplist_find_uint(
        changed, (size_t)changed_len,
        "kMRMediaRemoteNowPlayingInfoUniqueIdentifier", &uid_changed));
    CHECK(uid_changed != uid_first);
    CHECK(!bytes_contain_string(
        changed, (size_t)changed_len,
        "kMRMediaRemoteNowPlayingInfoArtworkIdentifier"));

    /* Without item ids on either side, identity falls back to the text
     * tuple: same strings keep the item, different strings change it. */
    CHECK(ap2_mrp_set_metadata(mrp, "Other Title", "Artist", "Album", 200000,
                               NULL));
    uint8_t *legacy = NULL;
    int legacy_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &legacy, &legacy_len));
    uint64_t uid_legacy = 0;
    CHECK(ap2_bplist_find_uint(
        legacy, (size_t)legacy_len,
        "kMRMediaRemoteNowPlayingInfoUniqueIdentifier", &uid_legacy));
    CHECK(uid_legacy == uid_changed);
    free(legacy);
    free(first);
    free(changed);

    uint8_t *large = make_padded_jpeg(153600);
    CHECK(large != NULL);
    CHECK(ap2_mrp_set_artwork(mrp, "image/jpeg", large, 153600, &info));
    uint8_t *large_payload = NULL;
    int large_payload_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(
        mrp, &large_payload, &large_payload_len));
    CHECK(large_payload_len > 153600);
    CHECK(bytes_contain(large_payload, (size_t)large_payload_len,
                        large, 153600));
    free(large_payload);
    free(large);

    CHECK(!ap2_mrp_set_artwork(mrp, "image/jpeg", k_baseline_jpeg,
                               (int)sizeof(k_baseline_jpeg) - 1, &info));
    CHECK(info.result == AP2_MRP_ARTWORK_INVALID_JPEG_ENVELOPE);
    uint8_t *cleared = NULL;
    int cleared_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &cleared, &cleared_len));
    CHECK(!bytes_contain_string(
        cleared, (size_t)cleared_len,
        "kMRMediaRemoteNowPlayingInfoArtworkIdentifier"));
    free(cleared);
    ap2_mrp_destroy(mrp);
    return true;
}

/* Locate the ArtworkIdentifier value in a serialized now-playing command: the
 * identifier is the only 16-character ASCII string object in that payload
 * (marker 0x5F, int-count 0x10 0x10, then 16 lowercase-hex characters). */
static bool find_artwork_identifier(const uint8_t *data, size_t len,
                                    char out[17])
{
    for (size_t i = 0; i + 19 <= len; i++) {
        if (data[i] != 0x5F || data[i + 1] != 0x10 || data[i + 2] != 0x10)
            continue;
        bool hex = true;
        for (size_t j = 0; j < 16 && hex; j++) {
            uint8_t c = data[i + 3 + j];
            hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }
        if (!hex) continue;
        memcpy(out, data + i + 3, 16);
        out[16] = '\0';
        return true;
    }
    return false;
}

static bool test_set_track_bundle(void)
{
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "Test sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    CHECK(mrp != NULL);

    /* First track with artwork: identity and image land in one state change. */
    ap2_mrp_artwork_info_t info;
    bool track_changed = false;
    CHECK(ap2_mrp_set_track(mrp, "Track One", "Artist", "Album", 180000,
                            "item-1", "image/jpeg", k_baseline_jpeg,
                            (int)sizeof(k_baseline_jpeg), &track_changed,
                            &info));
    CHECK(track_changed);
    CHECK(info.result == AP2_MRP_ARTWORK_ACCEPTED);
    uint8_t *first = NULL;
    int first_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &first, &first_len));
    uint64_t uid_first = 0;
    CHECK(ap2_bplist_find_uint(
        first, (size_t)first_len,
        "kMRMediaRemoteNowPlayingInfoUniqueIdentifier", &uid_first));
    CHECK(uid_first != 0);
    char id_first[17];
    CHECK(find_artwork_identifier(first, (size_t)first_len, id_first));
    free(first);

    /* Redundant bundle for the same item: uid stable, image a reported no-op
     * that keeps the identifier. */
    CHECK(ap2_mrp_set_track(mrp, "Track One", "Artist", "Album", 180000,
                            "item-1", "image/jpeg", k_baseline_jpeg,
                            (int)sizeof(k_baseline_jpeg), &track_changed,
                            &info));
    CHECK(!track_changed);
    CHECK(info.result == AP2_MRP_ARTWORK_UNCHANGED);
    uint8_t *again = NULL;
    int again_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &again, &again_len));
    uint64_t uid_again = 0;
    CHECK(ap2_bplist_find_uint(
        again, (size_t)again_len,
        "kMRMediaRemoteNowPlayingInfoUniqueIdentifier", &uid_again));
    CHECK(uid_again == uid_first);
    char id_again[17];
    CHECK(find_artwork_identifier(again, (size_t)again_len, id_again));
    CHECK(strcmp(id_again, id_first) == 0);
    free(again);

    /* Track change with byte-identical artwork (one album): fresh uid and a
     * fresh ArtworkIdentifier — tvOS drops a cover whose identifier was
     * already used by an earlier item. */
    CHECK(ap2_mrp_set_track(mrp, "Track Two", "Artist", "Album", 200000,
                            "item-2", "image/jpeg", k_baseline_jpeg,
                            (int)sizeof(k_baseline_jpeg), &track_changed,
                            &info));
    CHECK(track_changed);
    CHECK(info.result == AP2_MRP_ARTWORK_ACCEPTED);
    uint8_t *second = NULL;
    int second_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &second, &second_len));
    uint64_t uid_second = 0;
    CHECK(ap2_bplist_find_uint(
        second, (size_t)second_len,
        "kMRMediaRemoteNowPlayingInfoUniqueIdentifier", &uid_second));
    CHECK(uid_second != uid_first);
    char id_second[17];
    CHECK(find_artwork_identifier(second, (size_t)second_len, id_second));
    CHECK(strcmp(id_second, id_first) != 0);
    CHECK(bytes_contain(second, (size_t)second_len,
                        k_baseline_jpeg, sizeof(k_baseline_jpeg)));
    free(second);

    /* Track change with different artwork bytes: a new identifier. */
    uint8_t *other = make_padded_jpeg(44032);
    CHECK(other != NULL);
    CHECK(ap2_mrp_set_track(mrp, "Track Three", "Artist", "Album", 210000,
                            "item-3", "image/jpeg", other, 44032,
                            &track_changed, &info));
    CHECK(track_changed);
    CHECK(info.result == AP2_MRP_ARTWORK_ACCEPTED);
    uint8_t *third = NULL;
    int third_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &third, &third_len));
    char id_third[17];
    CHECK(find_artwork_identifier(third, (size_t)third_len, id_third));
    CHECK(strcmp(id_third, id_first) != 0);
    free(third);

    /* No artwork in the bundle for the same item (tag refinement): the
     * retained image and identifier stay. */
    CHECK(ap2_mrp_set_track(mrp, "Track Three (remastered)", "Artist", "Album",
                            210000, "item-3", NULL, NULL, 0, &track_changed,
                            &info));
    CHECK(!track_changed);
    CHECK(info.result == AP2_MRP_ARTWORK_NOT_APPLICABLE);
    uint8_t *refined = NULL;
    int refined_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &refined, &refined_len));
    char id_refined[17];
    CHECK(find_artwork_identifier(refined, (size_t)refined_len, id_refined));
    CHECK(strcmp(id_refined, id_third) == 0);
    free(refined);

    /* A probe-rejected image clears staging like set_artwork always does. */
    CHECK(ap2_mrp_set_track(mrp, "Track Three (remastered)", "Artist", "Album",
                            210000, "item-3", "image/jpeg", k_baseline_jpeg,
                            (int)sizeof(k_baseline_jpeg) - 1, &track_changed,
                            &info));
    CHECK(!track_changed);
    CHECK(info.result == AP2_MRP_ARTWORK_INVALID_JPEG_ENVELOPE);
    uint8_t *rejected = NULL;
    int rejected_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &rejected, &rejected_len));
    CHECK(!bytes_contain_string(
        rejected, (size_t)rejected_len,
        "kMRMediaRemoteNowPlayingInfoArtworkIdentifier"));
    free(rejected);

    /* No artwork in the bundle at a track change: the old track's image (a
     * fresh re-stage here) must not ride the new item. */
    CHECK(ap2_mrp_set_track(mrp, "Track Three (remastered)", "Artist", "Album",
                            210000, "item-3", "image/jpeg", other, 44032,
                            &track_changed, &info));
    CHECK(info.result == AP2_MRP_ARTWORK_ACCEPTED);
    CHECK(ap2_mrp_set_track(mrp, "Track Four", "Artist", "Album", 220000,
                            "item-4", NULL, NULL, 0, &track_changed, &info));
    CHECK(track_changed);
    CHECK(info.result == AP2_MRP_ARTWORK_NOT_APPLICABLE);
    uint8_t *bare = NULL;
    int bare_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &bare, &bare_len));
    CHECK(!bytes_contain_string(
        bare, (size_t)bare_len,
        "kMRMediaRemoteNowPlayingInfoArtworkIdentifier"));
    free(bare);
    free(other);

    ap2_mrp_destroy(mrp);
    puts("MRP set_track bundle tests passed");
    return true;
}

/* A duration-less bundle for the same item keeps the known total (the
 * timeline "update" push never re-supplies Duration, so a zero would strip
 * the receiver's total on the next replace push); a new item with unknown
 * duration must not inherit the previous track's length, and is live. */
static bool test_set_track_duration_keep(void)
{
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "Test sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    CHECK(mrp != NULL);

    ap2_mrp_artwork_info_t info;
    bool track_changed = false;
    CHECK(ap2_mrp_set_track(mrp, "Track One", "Artist", "Album", 180000,
                            "item-1", NULL, NULL, 0, &track_changed, &info));
    uint8_t *body = NULL;
    int body_len = 0;
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &body, &body_len));
    CHECK(bplist_contains_real(body, (size_t)body_len, 180.0));
    CHECK(!bytes_contain_string(body, (size_t)body_len,
                                "kMRMediaRemoteNowPlayingInfoIsAlwaysLive"));
    free(body);

    /* Tag refinement without a total (DURATION=0): the same item keeps its
     * known duration. */
    CHECK(ap2_mrp_set_track(mrp, "Track One (remastered)", "Artist", "Album",
                            0, "item-1", NULL, NULL, 0, &track_changed,
                            &info));
    CHECK(!track_changed);
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &body, &body_len));
    CHECK(bytes_contain_string(body, (size_t)body_len,
                               "kMRMediaRemoteNowPlayingInfoDuration"));
    CHECK(bplist_contains_real(body, (size_t)body_len, 180.0));
    CHECK(!bytes_contain_string(body, (size_t)body_len,
                                "kMRMediaRemoteNowPlayingInfoIsAlwaysLive"));
    free(body);

    /* A track change with unknown duration: no Duration key, not 180s, and
     * the item shows as live. */
    CHECK(ap2_mrp_set_track(mrp, "Track Two", "Artist", "Album", 0, "item-2",
                            NULL, NULL, 0, &track_changed, &info));
    CHECK(track_changed);
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &body, &body_len));
    CHECK(!bytes_contain_string(body, (size_t)body_len,
                                "kMRMediaRemoteNowPlayingInfoDuration"));
    CHECK(bytes_contain_string(body, (size_t)body_len,
                               "kMRMediaRemoteNowPlayingInfoIsAlwaysLive"));
    free(body);

    /* The settled total for the new item lands normally. */
    CHECK(ap2_mrp_set_track(mrp, "Track Two", "Artist", "Album", 200000,
                            "item-2", NULL, NULL, 0, &track_changed, &info));
    CHECK(!track_changed);
    CHECK(ap2_mrp_build_nowplaying_command(mrp, &body, &body_len));
    CHECK(bplist_contains_real(body, (size_t)body_len, 200.0));
    CHECK(!bytes_contain_string(body, (size_t)body_len,
                                "kMRMediaRemoteNowPlayingInfoIsAlwaysLive"));
    free(body);

    ap2_mrp_destroy(mrp);
    puts("MRP set_track duration keep tests passed");
    return true;
}

/* An iPhone controlling the receiver only sends its scrub when the seek
 * command (MRMediaRemoteCommand 24) is advertised as controllable by
 * scrubbing. */
static bool test_supportedcommands_scrubbable_seek(void)
{
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "Test sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    CHECK(mrp != NULL);

    ap2_pl_node *options = ap2_pl_dict();
    ap2_pl_dict_set(options,
                    "kMRMediaRemoteCommandInfoCanBeControlledByScrubbingKey",
                    ap2_pl_bool(true));
    ap2_pl_dict_set(options,
                    "kMRMediaRemoteCommandInfoSupportsReferencePosition",
                    ap2_pl_bool(false));
    ap2_pl_node *seek = ap2_pl_dict();
    ap2_pl_dict_set(seek, "kCommandInfoCommandKey", ap2_pl_int(24));
    ap2_pl_dict_set(seek, "kCommandInfoEnabledKey", ap2_pl_bool(true));
    ap2_pl_dict_set(seek, "kCommandInfoOptionsKey", options);
    uint8_t *expected = NULL;
    int expected_len = ap2_pl_serialize(seek, &expected);
    ap2_pl_free(seek);
    CHECK(expected_len > 0);

    uint8_t *body = NULL;
    int body_len = 0;
    CHECK(ap2_mrp_build_supportedcommands_command(mrp, &body, &body_len));
    CHECK(bytes_contain_string(body, (size_t)body_len,
                               "updateMRSupportedCommands"));
    /* Each command-info is its own serialized plist inside the list. */
    CHECK(bytes_contain(body, (size_t)body_len,
                        expected, (size_t)expected_len));
    free(expected);
    free(body);

    ap2_mrp_destroy(mrp);
    puts("MRP supported commands tests passed");
    return true;
}

/* Whether the list holds the enabled command-info entry, without options, of
 * an MRMediaRemoteCommand. */
static bool supported_commands_has(const uint8_t *body, int body_len,
                                   int command)
{
    ap2_pl_node *info = ap2_pl_dict();
    ap2_pl_dict_set(info, "kCommandInfoCommandKey", ap2_pl_int(command));
    ap2_pl_dict_set(info, "kCommandInfoEnabledKey", ap2_pl_bool(true));
    uint8_t *expected = NULL;
    int expected_len = ap2_pl_serialize(info, &expected);
    ap2_pl_free(info);
    bool found = expected_len > 0 &&
                 bytes_contain(body, (size_t)body_len,
                               expected, (size_t)expected_len);
    free(expected);
    return found;
}

/* Offset of the enabled command-info entry of shuffle (26) or repeat (25)
 * advertising `mode`, or -1 when the list does not hold it. The entries are
 * serialized in list order. */
static long supported_mode_offset(const uint8_t *body, int body_len,
                                  int command, int mode)
{
    ap2_pl_node *options = ap2_pl_dict();
    ap2_pl_dict_set(options,
                    command == 26 ? "kMRMediaRemoteCommandInfoShuffleMode"
                                  : "kMRMediaRemoteCommandInfoRepeatMode",
                    ap2_pl_int(mode));
    ap2_pl_node *info = ap2_pl_dict();
    ap2_pl_dict_set(info, "kCommandInfoCommandKey", ap2_pl_int(command));
    ap2_pl_dict_set(info, "kCommandInfoEnabledKey", ap2_pl_bool(true));
    ap2_pl_dict_set(info, "kCommandInfoOptionsKey", options);
    uint8_t *expected = NULL;
    int expected_len = ap2_pl_serialize(info, &expected);
    ap2_pl_free(info);
    long offset = expected_len > 0
                      ? bytes_offset(body, (size_t)body_len,
                                     expected, (size_t)expected_len)
                      : -1;
    free(expected);
    return offset;
}

/* The list holds the commands of the caller's controls only: the toggle goes
 * with pause, the skips and fast-forward/rewind with seek, and shuffle and
 * repeat lead it with their modes. */
static bool test_supportedcommands_controls(void)
{
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "Test sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    CHECK(mrp != NULL);
    uint8_t *body = NULL;
    int body_len = 0;

    /* Until the caller names its own: everything but stop. */
    static const int offered[] = { 0, 1, 2, 4, 5, 8, 9, 10, 11 };
    CHECK(ap2_mrp_build_supportedcommands_command(mrp, &body, &body_len));
    for (size_t i = 0; i < sizeof(offered) / sizeof(offered[0]); i++)
        CHECK(supported_commands_has(body, body_len, offered[i]));
    CHECK(!supported_commands_has(body, body_len, 3));
    CHECK(bytes_contain_string(
        body, (size_t)body_len,
        "kMRMediaRemoteCommandInfoCanBeControlledByScrubbingKey"));
    CHECK(bytes_contain_string(
        body, (size_t)body_len,
        "kMRMediaRemoteCommandInfoPreferredIntervalsKey"));
    CHECK(!bytes_contain_string(body, (size_t)body_len,
                                "kMRMediaRemoteCommandInfoShuffleMode"));
    CHECK(!bytes_contain_string(body, (size_t)body_len,
                                "kMRMediaRemoteCommandInfoRepeatMode"));
    free(body);

    /* A live source that can be started and stopped only. */
    ap2_mrp_set_controls(mrp, AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_PLAY) |
                                  AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_STOP));
    static const int left_out[] = { 1, 2, 4, 5, 8, 9, 10, 11 };
    CHECK(ap2_mrp_build_supportedcommands_command(mrp, &body, &body_len));
    CHECK(supported_commands_has(body, body_len, 0));
    CHECK(supported_commands_has(body, body_len, 3));
    for (size_t i = 0; i < sizeof(left_out) / sizeof(left_out[0]); i++)
        CHECK(!supported_commands_has(body, body_len, left_out[i]));
    CHECK(!bytes_contain_string(
        body, (size_t)body_len,
        "kMRMediaRemoteCommandInfoCanBeControlledByScrubbingKey"));
    CHECK(!bytes_contain_string(
        body, (size_t)body_len,
        "kMRMediaRemoteCommandInfoPreferredIntervalsKey"));
    free(body);

    /* Shuffle and repeat offered: they lead the list, enabled, off (1) until
     * set; seek (24) follows them. */
    ap2_mrp_set_controls(mrp, AP2_REMOTE_CONTROLS_DEFAULT |
                                  AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_SHUFFLE) |
                                  AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_REPEAT));
    CHECK(ap2_mrp_build_supportedcommands_command(mrp, &body, &body_len));
    long shuffle_at = supported_mode_offset(body, body_len, 26, 1);
    long repeat_at = supported_mode_offset(body, body_len, 25, 1);
    static const char scrub[] =
        "kMRMediaRemoteCommandInfoCanBeControlledByScrubbingKey";
    long seek_at = bytes_offset(body, (size_t)body_len, scrub, strlen(scrub));
    CHECK(shuffle_at >= 0 && shuffle_at < repeat_at && repeat_at < seek_at);
    for (size_t i = 0; i < sizeof(offered) / sizeof(offered[0]); i++)
        CHECK(supported_commands_has(body, body_len, offered[i]));
    free(body);

    /* Shuffle on is advertised as songs (3), repeat as the mode set. */
    ap2_mrp_set_shuffle(mrp, true);
    ap2_mrp_set_repeat(mrp, AP2_REMOTE_REPEAT_ONE);
    CHECK(ap2_mrp_build_supportedcommands_command(mrp, &body, &body_len));
    CHECK(supported_mode_offset(body, body_len, 26, 3) >= 0);
    CHECK(supported_mode_offset(body, body_len, 25, 2) >= 0);
    CHECK(supported_mode_offset(body, body_len, 26, 1) < 0);
    CHECK(supported_mode_offset(body, body_len, 25, 1) < 0);
    free(body);
    ap2_mrp_set_repeat(mrp, AP2_REMOTE_REPEAT_ALL);
    CHECK(ap2_mrp_build_supportedcommands_command(mrp, &body, &body_len));
    CHECK(supported_mode_offset(body, body_len, 25, 3) >= 0);
    free(body);

    /* Not offered, they stay out whatever their modes. */
    ap2_mrp_set_controls(mrp, AP2_REMOTE_CONTROLS_DEFAULT);
    CHECK(ap2_mrp_build_supportedcommands_command(mrp, &body, &body_len));
    CHECK(!bytes_contain_string(body, (size_t)body_len,
                                "kMRMediaRemoteCommandInfoShuffleMode"));
    CHECK(!bytes_contain_string(body, (size_t)body_len,
                                "kMRMediaRemoteCommandInfoRepeatMode"));
    free(body);

    ap2_mrp_destroy(mrp);
    puts("MRP supported commands controls tests passed");
    return true;
}

/* Read the protobuf varint at *pos, advancing past it. */
static bool pb_read_varint(const uint8_t *data, size_t len, size_t *pos,
                           uint64_t *out)
{
    *out = 0;
    for (unsigned shift = 0; shift < 64 && *pos < len; shift += 7) {
        uint8_t b = data[(*pos)++];
        *out |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) return true;
    }
    return false;
}

/* The bytes of length-delimited field `field` of a protobuf message. */
static bool pb_find_bytes(const uint8_t *msg, size_t len, uint32_t field,
                          const uint8_t **out, size_t *out_len)
{
    size_t pos = 0;
    uint64_t key, value;
    while (pos < len) {
        if (!pb_read_varint(msg, len, &pos, &key)) return false;
        switch (key & 7) {
        case 0:
            if (!pb_read_varint(msg, len, &pos, &value)) return false;
            break;
        case 1:
            pos += 8;
            break;
        case 5:
            pos += 4;
            break;
        case 2:
            if (!pb_read_varint(msg, len, &pos, &value) || value > len - pos)
                return false;
            if (key >> 3 == field) {
                *out = msg + pos;
                *out_len = (size_t)value;
                return true;
            }
            pos += (size_t)value;
            break;
        default:
            return false;
        }
    }
    return false;
}

/* Whether string field `field` of a protobuf message is `value`. */
static bool pb_string_is(const uint8_t *msg, size_t len, uint32_t field,
                         const char *value)
{
    const uint8_t *s = NULL;
    size_t n = 0;
    return pb_find_bytes(msg, len, field, &s, &n) && n == strlen(value) &&
           memcmp(s, value, n) == 0;
}

/* The origin registration names the application and the system media app as
 * a real iPhone does: MediaRemote's daemon and Music. */
static bool test_deviceinfo_identity(void)
{
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "Test sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    CHECK(mrp != NULL);
    uint8_t *body = NULL;
    int body_len = 0;
    CHECK(ap2_mrp_build_deviceinfo_command(mrp, &body, &body_len));

    /* params.data: the varint-length-prefixed ProtocolMessage, whose field
     * 20 is the DeviceInfoMessage. */
    const uint8_t *data = NULL, *info = NULL;
    size_t data_len = 0, info_len = 0, pos = 0;
    uint64_t msg_len = 0;
    CHECK(ap2_bplist_find_data(body, (size_t)body_len, "data",
                               &data, &data_len));
    CHECK(pb_read_varint(data, data_len, &pos, &msg_len));
    CHECK(msg_len == data_len - pos);
    CHECK(pb_find_bytes(data + pos, data_len - pos, 20, &info, &info_len));
    CHECK(pb_string_is(info, info_len, 5, "com.apple.mediaremoted"));
    CHECK(pb_string_is(info, info_len, 12, "com.apple.Music"));
    free(body);

    ap2_mrp_destroy(mrp);
    puts("MRP device info identity tests passed");
    return true;
}

/* The now-playing client names the caller's app as its bundle identifier, and
 * none without one; its display name stays the sender name. */
static bool test_nowplayingclient_app_id(void)
{
    struct ap2_mrp_ctx *mrp = ap2_mrp_create(
        "127.0.0.1", 7000, NULL, "0011223344556677", "Test sender",
        "11111111-1111-1111-1111-111111111111",
        "22222222-2222-2222-2222-222222222222", NULL, 0);
    CHECK(mrp != NULL);
    static const char app_id[] = "io.music-assistant.mobile-client";
    uint8_t *body = NULL;
    int body_len = 0;
    const uint8_t *client = NULL, *bundle = NULL;
    size_t client_len = 0, bundle_len = 0;

    /* Until the caller names its app: no bundle identifier. */
    CHECK(ap2_mrp_build_nowplayingclient_command(mrp, &body, &body_len));
    CHECK(bytes_contain_string(body, (size_t)body_len,
                               "updateMRNowPlayingClient"));
    CHECK(ap2_bplist_find_data(body, (size_t)body_len, "mrNowPlayingClient",
                               &client, &client_len));
    CHECK(!pb_find_bytes(client, client_len, 2, &bundle, &bundle_len));
    CHECK(pb_string_is(client, client_len, 7, "Test sender"));
    free(body);

    ap2_mrp_set_client_app_id(mrp, app_id);
    CHECK(ap2_mrp_build_nowplayingclient_command(mrp, &body, &body_len));
    CHECK(ap2_bplist_find_data(body, (size_t)body_len, "mrNowPlayingClient",
                               &client, &client_len));
    CHECK(pb_string_is(client, client_len, 2, app_id));
    CHECK(pb_string_is(client, client_len, 7, "Test sender"));
    free(body);

    /* An empty app id names none again. */
    ap2_mrp_set_client_app_id(mrp, "");
    CHECK(ap2_mrp_build_nowplayingclient_command(mrp, &body, &body_len));
    CHECK(ap2_bplist_find_data(body, (size_t)body_len, "mrNowPlayingClient",
                               &client, &client_len));
    CHECK(!pb_find_bytes(client, client_len, 2, &bundle, &bundle_len));
    CHECK(pb_string_is(client, client_len, 7, "Test sender"));
    free(body);

    ap2_mrp_destroy(mrp);
    puts("MRP now-playing client app id tests passed");
    return true;
}

typedef struct {
    ap2_mrp_serial_t serial;
    atomic_int active;
    atomic_int max_active;
} serial_test_ctx_t;

static void *serial_test_worker(void *arg)
{
    serial_test_ctx_t *ctx = arg;
    for (int i = 0; i < 1000; i++) {
        ap2_mrp_serial_lock(&ctx->serial);
        int active = atomic_fetch_add(&ctx->active, 1) + 1;
        int observed = atomic_load(&ctx->max_active);
        while (active > observed &&
               !atomic_compare_exchange_weak(
                   &ctx->max_active, &observed, active)) {}
        sched_yield();
        atomic_fetch_sub(&ctx->active, 1);
        ap2_mrp_serial_unlock(&ctx->serial);
    }
    return NULL;
}

static bool test_push_result_scope(void)
{
    ap2_mrp_push_result_t first = ap2_mrp_push_result_empty();
    ap2_mrp_push_result_t second = ap2_mrp_push_result_empty();
    first.overall_status = 503;
    first.nowplaying_status = 400;
    CHECK(second.overall_status == -1);
    CHECK(second.nowplaying_status == 0);

    serial_test_ctx_t ctx = {0};
    ap2_mrp_serial_init(&ctx.serial);
    pthread_t threads[4];
    for (size_t i = 0; i < 4; i++)
        CHECK(pthread_create(
                  &threads[i], NULL, serial_test_worker, &ctx) == 0);
    for (size_t i = 0; i < 4; i++)
        CHECK(pthread_join(threads[i], NULL) == 0);
    CHECK(atomic_load(&ctx.active) == 0);
    CHECK(atomic_load(&ctx.max_active) == 1);
    ap2_mrp_serial_destroy(&ctx.serial);
    puts("MRP push status scope and serialization tests passed");
    return true;
}

static bool probe_generated_case(const char *path)
{
    uint8_t *data = NULL;
    size_t size = 0;
    char content_type[32];
    char error[160];
    CHECK(artwork_load(path, &data, &size, content_type,
                       error, sizeof(error)));
    ap2_mrp_artwork_info_t info;
    ap2_mrp_artwork_result_t result =
        ap2_mrp_probe_artwork(content_type, data, size, &info);
    free(data);
    CHECK(result == AP2_MRP_ARTWORK_ACCEPTED);
    printf("%s: %zu bytes %ux%u SOF=0x%02x components=%u progressive=%d\n",
           path, size, info.width, info.height, info.sof_marker,
           info.components, info.progressive);
    return true;
}

int main(int argc, char **argv)
{
    if (!test_local_file_boundary() ||
        !test_mrp_probe_boundary() ||
        !test_decoder_valid_profile_fixtures() ||
        !test_nowplaying_command_payload() ||
        !test_set_track_bundle() ||
        !test_set_track_duration_keep() ||
        !test_supportedcommands_scrubbable_seek() ||
        !test_supportedcommands_controls() ||
        !test_deviceinfo_identity() ||
        !test_nowplayingclient_app_id() ||
        !test_push_result_scope())
        return 1;
    for (int i = 1; i < argc; i++) {
        if (!probe_generated_case(argv[i])) return 1;
    }
    puts("MRP artwork probe tests passed");
    return 0;
}
