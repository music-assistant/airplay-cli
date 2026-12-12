#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "raop_client.h"
#include "raop_session.h"

struct raopcl_s {
    raop_state_t state;
    uint32_t latency;
    uint32_t sample_rate;
};

static uint64_t mock_now;
static struct raopcl_s *last_client;
static uint64_t last_start;
static int pause_calls;
static int stop_calls;
static int flush_calls;
static int start_calls;
static bool flush_result;

uint64_t raopcl_get_ntp(struct ntp_s *ntp)
{
    (void)ntp;
    return mock_now;
}

raop_state_t raopcl_state(struct raopcl_s *client)
{
    return client->state;
}

uint32_t raopcl_latency(struct raopcl_s *client)
{
    return client->latency;
}

uint32_t raopcl_sample_rate(struct raopcl_s *client)
{
    return client->sample_rate;
}

void raopcl_pause(struct raopcl_s *client)
{
    last_client = client;
    pause_calls++;
}

void raopcl_stop(struct raopcl_s *client)
{
    last_client = client;
    stop_calls++;
}

bool raopcl_flush(struct raopcl_s *client)
{
    last_client = client;
    flush_calls++;
    if (flush_result) client->state = RAOP_FLUSHED;
    return flush_result;
}

bool raopcl_start_at(struct raopcl_s *client, uint64_t start_time)
{
    last_client = client;
    last_start = start_time;
    start_calls++;
    return true;
}

static uint64_t unix_ms_to_ntp(uint64_t ms)
{
    return ((ms / 1000) << 32) | (((ms % 1000) << 32) / 1000);
}

static uint64_t ntp_to_unix_ms(uint64_t ntp)
{
    return (ntp >> 32) * 1000ULL + (((ntp & 0xFFFFFFFFULL) * 1000ULL) >> 32);
}

/* Audible instant (unix ms) of the last start handed to libraop. */
static uint64_t last_start_audible_ms(const struct raopcl_s *client)
{
    return ntp_to_unix_ms(last_start +
                          TS2NTP(client->latency, client->sample_rate));
}

static void reset_mocks(void)
{
    last_client = NULL;
    last_start = 0;
    pause_calls = 0;
    stop_calls = 0;
    flush_calls = 0;
    start_calls = 0;
    flush_result = true;
}

int main(void)
{
    struct raopcl_s client = {
        .state = RAOP_FLUSHED,
        .latency = 11025,
        .sample_rate = 44100,
    };
    const uint64_t now_ms = 1700000000000ULL;
    const uint64_t future_ms = now_ms + 3000;
    mock_now = unix_ms_to_ntp(now_ms);
    reset_mocks();

    assert(raop_session_commit(&client, future_ms, NULL) == AP2_COMMIT_OK);
    assert(last_client == &client);
    assert(pause_calls == 0);
    assert(stop_calls == 1);
    assert(flush_calls == 0);
    assert(start_calls == 1);
    assert(last_start + TS2NTP(client.latency, client.sample_rate) ==
           unix_ms_to_ntp(future_ms));

    client.state = RAOP_STREAMING;
    const uint64_t replacement_ms = future_ms + 5000;
    assert(raop_session_commit(&client, replacement_ms, NULL) == AP2_COMMIT_OK);
    assert(last_client == &client);
    assert(pause_calls == 0);
    assert(stop_calls == 2);
    assert(flush_calls == 1);
    assert(start_calls == 2);
    assert(last_start + TS2NTP(client.latency, client.sample_rate) ==
           unix_ms_to_ntp(replacement_ms));

    /* Once the line the flush above named has passed, a 0 takes the minimum
     * lead. */
    mock_now = unix_ms_to_ntp(replacement_ms + 1000);
    client.state = RAOP_FLUSHED;
    assert(raop_session_commit(&client, 0, NULL) == AP2_COMMIT_OK);
    assert(last_start + TS2NTP(client.latency, client.sample_rate) ==
           mock_now + MS2NTP(200));

    client.state = RAOP_STREAMING;
    assert(raop_session_standby(&client));
    assert(client.state == RAOP_FLUSHED);
    assert(stop_calls == 4);
    int stops_after_standby = stop_calls;
    int flushes_after_standby = flush_calls;
    assert(raop_session_standby(&client));
    assert(stop_calls == stops_after_standby + 1);
    assert(flush_calls == flushes_after_standby);

    /* Standby keeps the same connected libraop client reusable. A later
     * commanded START only re-anchors it; no reconnect API is involved. */
    const uint64_t post_standby_ms = replacement_ms + 5000;
    assert(raop_session_commit(&client, post_standby_ms, NULL) == AP2_COMMIT_OK);
    assert(last_client == &client);
    assert(start_calls == 4);
    assert(last_start + TS2NTP(client.latency, client.sample_rate) ==
           unix_ms_to_ntp(post_standby_ms));

    client.state = RAOP_STREAMING;
    assert(raop_session_pause(&client));
    assert(pause_calls == 1);
    assert(client.state == RAOP_FLUSHED);
    int stops_before_resume = stop_calls;
    assert(raop_session_resume(&client));
    assert(stop_calls == stops_before_resume);
    assert(start_calls == 5);
    assert(last_start + TS2NTP(client.latency, client.sample_rate) ==
           mock_now + MS2NTP(200));

    /* raop_session_flush discards the receiver buffer in place: stop, and flush
     * only when currently streaming (a warm seek's FLUSH half). */
    reset_mocks();
    client.state = RAOP_STREAMING;
    assert(raop_session_flush(&client));
    assert(stop_calls == 1);
    assert(flush_calls == 1);
    assert(client.state == RAOP_FLUSHED);
    assert(raop_session_flush(&client));   /* already flushed: stop only */
    assert(stop_calls == 2);
    assert(flush_calls == 1);

    /* raop_session_start_at re-anchors a flushed stream without stopping or
     * flushing again (the START half after a FLUSH). */
    reset_mocks();
    client.state = RAOP_FLUSHED;
    const uint64_t resume_ms = 1700000123000ULL;
    assert(raop_session_start_at(&client, resume_ms, NULL) == AP2_COMMIT_OK);
    assert(stop_calls == 0);
    assert(flush_calls == 0);
    assert(start_calls == 1);
    assert(last_start + TS2NTP(client.latency, client.sample_rate) ==
           unix_ms_to_ntp(resume_ms));

    /* A START with no FLUSH before it re-anchors like the first START. It
     * lands beyond the start above, whose head that flush names. */
    reset_mocks();
    client.state = RAOP_STREAMING;
    const uint64_t restart_ms = resume_ms + 1000;
    assert(raop_session_start_at(&client, restart_ms, NULL) == AP2_COMMIT_OK);
    assert(stop_calls == 1);
    assert(flush_calls == 1);
    assert(start_calls == 1);
    assert(last_start + TS2NTP(client.latency, client.sample_rate) ==
           unix_ms_to_ntp(restart_ms));

    /* The delivery-head projection: a sent chunk's playtime plus its duration
     * is the audible instant of the chunk that follows it. 352 frames is
     * 7.98 ms at 44100 Hz and 7.33 ms at 48000 Hz, so a playtime on an exact
     * second projects 7 whole ms forward at either rate. No playtime yet (0)
     * means the head is unknown. */
    assert(raop_session_next_head_unix_ms(0, 352, 44100) == 0);
    assert(raop_session_next_head_unix_ms(unix_ms_to_ntp(now_ms), 352, 44100) ==
           now_ms + 7);
    assert(raop_session_next_head_unix_ms(unix_ms_to_ntp(now_ms), 352, 48000) ==
           now_ms + 7);

    /* A START after a FLUSH has to clear the head the flush named: the
     * receiver drops audio stamped below it (philippe44/libraop#60). While
     * the stream plays that head is audible one latency from the flush; two
     * chunks of margin (16 ms) put the start above it. Latency 2.25 s: the
     * 2 s lead plus libraop's 250 ms. */
    reset_mocks();
    client.latency = 99225;
    const uint64_t flush_ms = now_ms + 600000;   /* past every earlier start */
    const uint64_t line_ms = flush_ms + 2265;
    mock_now = unix_ms_to_ntp(flush_ms);
    client.state = RAOP_STREAMING;
    assert(raop_session_flush(&client));
    uint64_t at_ms = 0;
    /* The 500 ms group lead lands below the line: corrected forward by the
     * floor plus one lead of retry slack, and the ack names that instant. */
    assert(raop_session_start_at(&client, flush_ms + 500, &at_ms) ==
           AP2_COMMIT_OK);
    assert(at_ms >= line_ms + 200 && at_ms <= line_ms + 201);
    assert(last_start_audible_ms(&client) == at_ms);

    /* The lead the line takes is what the warm lead reports, and a start at
     * exactly that lead is honored. */
    assert(raop_session_warm_lead_ms(&client) == 2266);
    mock_now = unix_ms_to_ntp(flush_ms + 10000);
    client.state = RAOP_STREAMING;
    assert(raop_session_flush(&client));
    const uint64_t warm_ms = flush_ms + 10000 + 2266;
    assert(raop_session_start_at(&client, warm_ms, &at_ms) == AP2_COMMIT_OK);
    assert(at_ms == warm_ms);
    assert(last_start + TS2NTP(client.latency, client.sample_rate) ==
           unix_ms_to_ntp(warm_ms));

    /* A corrective round re-STARTs a playing stream: commit flushes it, so
     * the instant has to clear that flush's line as well. */
    mock_now = unix_ms_to_ntp(flush_ms + 20000);
    client.state = RAOP_STREAMING;
    assert(raop_session_start_at(&client, flush_ms + 20000 + 500, &at_ms) ==
           AP2_COMMIT_OK);
    assert(at_ms >= flush_ms + 20000 + 2265 + 200);

    /* A quick pause: the resume continues the paused backlog, which the
     * receiver plays, so it starts at the minimum lead. */
    mock_now = unix_ms_to_ntp(flush_ms + 30000);
    client.state = RAOP_STREAMING;
    assert(raop_session_pause(&client));
    assert(raop_session_resume(&client));
    assert(last_start + TS2NTP(client.latency, client.sample_rate) ==
           mock_now + MS2NTP(200));

    /* That re-sent backlog runs the head a latency past the resume, so a
     * flush right after it names a line that much further out. */
    client.state = RAOP_STREAMING;
    assert(raop_session_flush(&client));
    assert(raop_session_start_at(&client, flush_ms + 30000 + 2300, &at_ms) ==
           AP2_COMMIT_OK);
    assert(at_ms >= flush_ms + 30000 + 200 + 2265 + 200);

    /* A PLAY on a stream that was never paused changes nothing, so a flush
     * after it still names the head of the far-out start before it. */
    mock_now = unix_ms_to_ntp(flush_ms + 35000);
    client.state = RAOP_FLUSHED;
    const uint64_t far_ms = flush_ms + 35000 + 9000;
    assert(raop_session_start_at(&client, far_ms, &at_ms) == AP2_COMMIT_OK);
    assert(at_ms == far_ms);
    client.state = RAOP_STREAMING;
    int starts_before_play = start_calls;
    assert(raop_session_resume(&client));
    assert(start_calls == starts_before_play);
    assert(raop_session_flush(&client));
    assert(raop_session_start_at(&client, flush_ms + 35000 + 2416, &at_ms) ==
           AP2_COMMIT_OK);
    assert(at_ms >= far_ms + 15 + 200);

    /* A forgotten client keeps no line: a new client at the same address
     * starts at the minimum lead. */
    mock_now = unix_ms_to_ntp(flush_ms + 40000);
    client.state = RAOP_STREAMING;
    assert(raop_session_flush(&client));
    raop_session_forget(&client);
    assert(raop_session_start_at(&client, flush_ms + 40000 + 500, &at_ms) ==
           AP2_COMMIT_OK);
    assert(at_ms == flush_ms + 40000 + 500);

    /* The warm lead follows the latency libraop runs with, at either rate. */
    client.latency = 11025;
    assert(raop_session_warm_lead_ms(&client) == 266);
    client.sample_rate = 48000;
    client.latency = 108000;
    assert(raop_session_warm_lead_ms(&client) == 2265);
    client.sample_rate = 44100;
    client.latency = 11025;
    assert(raop_session_warm_lead_ms(NULL) == 0);

    client.state = RAOP_DOWN;
    assert(raop_session_commit(&client, future_ms, NULL) != AP2_COMMIT_OK);
    assert(!raop_session_standby(&client));
    assert(!raop_session_flush(&client));
    assert(raop_session_start_at(&client, future_ms, NULL) != AP2_COMMIT_OK);
    assert(!raop_session_pause(&client));
    assert(!raop_session_resume(&client));

    puts("RAOP command-only session tests passed");
    return 0;
}
