/* MintVID - the task that reads a Twitch channel's chat during playback. */
#ifndef CHAT_TASK_H
#define CHAT_TASK_H

#include "../core/mr_twitch_chat.h"

/* Start reading a channel's chat. 0 if the task could not be started. */
int chat_start(const char *channel);
/* Counts up when there is something new to show, about once a second at most.
 * Comparing it is all a frequent poll should do. */
extern volatile unsigned long chat_updates;
/* Copies the messages. Never waits. */
void chat_read(mr_chat_log *log);
/* Ends the task and waits until it is gone: its code is in this program. Safe
 * when it never started. Call both from the main task. */
void chat_stop(void);

#endif /* CHAT_TASK_H */
