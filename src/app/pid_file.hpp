#ifndef PID_FILE_HPP
#define PID_FILE_HPP

#include <cstdio>
#include <fstream>
#include <string>
#include <unistd.h>

// Writes the process id to `path` on write() and deletes the file on remove().
// Removal is explicit (not in the destructor) because the shutdown sequence removes it at a
// specific point: after the display is restored, before waiting for a stuck DVR worker.
class PidFile {
public:
    explicit PidFile(std::string path) : path_(std::move(path)) {}

    void write() const
    {
        std::ofstream file(path_);
        file << getpid();
    }

    void remove() const { std::remove(path_.c_str()); }

private:
    std::string path_;
};

#endif  // PID_FILE_HPP
