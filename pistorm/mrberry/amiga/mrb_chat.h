/* MintVID: Twitch chat beside mrberry's window (see mrb_chat.c). */
#ifndef MRB_CHAT_H
#define MRB_CHAT_H

/* Starts chat for a Twitch URL; does nothing for anything else. */
void mrb_chat_start(const char *url);
/* Draws new messages, if any. Cheap when there are none. */
void mrb_chat_service(void);

#endif
