// What coop_scenes.c reads from the running game (Switch 1.0.0). See sshd/docs/coop-scenes.md for how each was found.
#pragma once
#include "../rt.h"

#define SC_EM (MAIN_BASE + 0x182ded8ull)        // EventManager::sInstance
#define SC_SET_EVENT (MAIN_BASE + 0xb702f0ull)  // EventManager::setEvent(actor, Event *, actor2): 0 = refused (a request of equal or higher priority waits)
#define SC_FINISH_EVENT (MAIN_BASE + 0xb70b84ull)  // EventManager::finishEvent(actor, name): read in the code, acts only in state 2 for that actor and name
#define SC_EM_REQ_PENDING 0x8                   // u8: a request waits
#define SC_EM_REQ 0x50                          // the requested event: the Event object without its vtable (0x48 bytes)
#define SC_EM_CUR 0xe0                          // the current event, same layout
#define SC_EM_OWNER 0xb0                        // the actor the running event belongs to
#define SC_EM_STATE 0x248
#define SC_EM_FLAGS 0x24c
// offsets inside the Event body (+8 of the object)
#define SC_EV_PRIORITY 0x0
#define SC_EV_EFLAGS 0x4
#define SC_EV_ROOM 0x8
#define SC_EV_TOOLID 0xc
#define SC_EV_NAME 0x10                          // char[32]
#define SC_EV_ZEV 0x30
#define SC_EV_CB1 0x38
#define SC_EV_CB2 0x40
#define SC_EV_BODY 0x48
#define SC_EV_OBJECT 0x50
#define SC_MSG (MAIN_BASE + 0x183ca18ull)       // dLytMsgWindow_c::sInstance
