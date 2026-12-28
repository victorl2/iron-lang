/* io_record.c: the recorder in force (io_record.h). */
#include "util/io_record.h"

#ifndef _WIN32
const IronIoRecorder *iron_io_recorder = NULL;
#endif
