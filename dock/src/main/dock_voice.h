#pragma once

#include "dock_ble.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { DOCK_VOICE_MAX_SECONDS = 60 };

bool dock_voice_start(const dock_session_row_t *thread);
void dock_voice_stop(bool send);
// 录音结束或未开始时返回 -1。录满并等待松键时返回 0。
int32_t dock_voice_remaining_ms(void);
const char *dock_voice_message(void);

#ifdef __cplusplus
}
#endif
