// Stand-in for the header new-probe.ps1 generates
#pragma once
#define PROBE_ID         "test"
#define PROBE_ID_W       L"test"
#define PROBE_NAME       "test"
#define PROBE_RVA        0u
#define PROBE_TIMESTAMP  0u
#define PROBE_IMAGE_SIZE 0u
#define PROBE_BYTES      0, 0, 0, 0, 0
#ifndef PROBE_LEAVE
#define PROBE_LEAVE      0
#endif
#define PROBE_STACK_BYTES 20 // std_call in stub-test.cpp, 32-bit
#define PROBE_CALLBACKS  "test/callbacks.inl"
