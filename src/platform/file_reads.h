// How the title reads its files, and what that takes, for the log.
#ifndef X360_FILE_READS_H
#define X360_FILE_READS_H

#include <cstdint>
#include <cstdio>
#include <string>

// To be called for each file opened to read, before anything is read: newlib fills its own buffer 1 KB at a time however
// much is asked for, and each time is a trip to the disk's driver. Without one, a read goes whole to where it is wanted.
void file_reads_whole(std::FILE *file);

// fread, counted as this file's. After a large read, the same amount that follows is read by a thread meanwhile: the game
// goes through its archives in pieces of 1 MB, and unpacks each before it asks for the next.
size_t file_reads_read(void *to, size_t bytes, std::FILE *file);
// How many of these bytes are there: the end of a packed archive comes after the game has its read back. wait: till there are
// some. All of them for any other place in memory.
uint32_t file_reads_ready(const void *from, uint32_t bytes, bool wait);
// Logs a read that took far longer than its bytes need, as one that waits for the disk to start turning.
void file_reads_slow(const char *what, size_t bytes, uint64_t us);
// Before the file is closed: logs what was read of it, if that was much.
void file_reads_closing(std::FILE *file, const std::string &name);
// What has been read since the last call.
void file_reads_log_use();

#endif
