// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_FP_CLIENT_H
#define PIANO_FP_CLIENT_H
#include <IOKit/IOKitLib.h>
#include "piano_gfpia.h"

typedef struct { io_connect_t connection; } PianoFpClient;

kern_return_t piano_fp_open(PianoFpClient *);
void piano_fp_close(PianoFpClient *);
GfTransport piano_fp_transport(PianoFpClient *);
#endif
