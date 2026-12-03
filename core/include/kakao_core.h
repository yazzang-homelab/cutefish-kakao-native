#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KakaoCore KakaoCore;

/* Creates the async Rust LOCO core runtime + SQLite store.
 * config_dir: optional UTF-8 path (NULL uses ~/.config/cutefish-kakao).
 * demo_mode: non-zero starts with a realistic offline Korean demo session.
 */
KakaoCore* kakao_core_create(const char* config_dir, int demo_mode);

/* Shuts down background threads/tasks cleanly and frees all resources. */
void kakao_core_destroy(KakaoCore* core);

/* Returns the Linux eventfd descriptor signalled whenever events are queued.
 * UI event loop watches this fd for EPOLLIN, reads uint64_t(1)s, and drains
 * kakao_core_poll_event().
 */
int kakao_core_event_fd(const KakaoCore* core);

/* Enqueues a JSON command string (UTF-8) for the core engine.
 * Returns 0 on success, non-zero on invalid input or closed core.
 */
int kakao_core_send_command(KakaoCore* core, const char* json_utf8);

/* Pops the next pending JSON event string (UTF-8), or NULL if queue is empty.
 * Caller must release non-NULL pointers with kakao_core_free_string().
 */
char* kakao_core_poll_event(KakaoCore* core);

/* Frees a UTF-8 string returned by kakao_core_poll_event(). */
void kakao_core_free_string(char* ptr);

/* Downloads a public Kakao CDN URL into cache_dir/media/<sha1>.<ext>.
 * Blocking call safe to invoke from UI worker threads.
 * Writes HTTP status (200 on success/cache hit, or error code/0) to out_http_status if non-NULL.
 * Returns newly allocated local path UTF-8 string (free with kakao_core_free_string) or NULL on failure.
 */
char* kakao_core_download_public_media(const char* url,
                                       const char* cache_dir,
                                       const char* ext,
                                       int* out_http_status);

#ifdef __cplusplus
}
#endif
