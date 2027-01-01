// The program's name - only here. Another name: change these four lines, then run BUILD.bat (the files, the window, the
// layers and the settings folder all follow). No spaces in the ID; the last two are the ID in capitals and in small letters.
#define APP_NAME "PSVR2 Clarity"
#define APP_ID "PSVR2Clarity"
#define APP_ID_UPPER "PSVR2CLARITY"
#define APP_ID_LOWER "psvr2clarity"
// Where its builds are published: the window looks here for a newer one
#define APP_REPO "egonixaimgod/PSVR2-Clarity"

#ifndef RC_INVOKED
#pragma once
#define APP_WIDE_(x) L##x
#define APP_WIDE(x) APP_WIDE_(x)
#define APP_NAME_W APP_WIDE(APP_NAME)
#define APP_ID_W APP_WIDE(APP_ID)
#define APP_ID_UPPER_W APP_WIDE(APP_ID_UPPER)
#define APP_ID_LOWER_W APP_WIDE(APP_ID_LOWER)
#endif
