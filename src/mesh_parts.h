#pragma once
#include <cstdint>

// The parts of one vehicle lying on one ground mesh, shared by the collision pass's threads (mesh_parts.cpp). mt_dispatch.cpp calls:
void mesh_parts_begin(void* dispatcher, int threads); // the physics thread, before a parallel pass
void mesh_parts_thread(int slot);                     // each thread of the pass, before its pairs
uint64_t mesh_parts_others();                         // cycles other threads spent on this thread's pairs since the last call
uint64_t mesh_parts_help();                           // a thread without pairs: works on open lists; cycles spent, 0 = nothing to do
bool mesh_parts_coming();                             // a big vehicle's parts are being written down: soon there may be something to do
void mesh_parts_thread_end();                         // each thread, at the end of its share
void mesh_parts_end();                                // the physics thread, after the pass
