// Processes without access to files, the network or other programs, for everything that deals with the contents of a
// PDF: this same program, started in an AppContainer. If one can't be made, nothing is opened.
#pragma once
#include <functional>
#include <vector>
#include "protocol.h"

// Thrown when a sandbox is gone. It can be used again: the next call starts a new one.
struct Lost {
    enum Why { CRASHED, SLOW, NOSANDBOX, NOENGINE } why;
    DWORD code = 0;  // Windows error
};

class Sandbox {
public:
    enum Role { Pdf, Ocr, Probe, ProbeOcr };  // the last two are for the tests, see unit_test.cpp
    explicit Sandbox(Role r) : role(r) {}
    ~Sandbox() { Kill(); }
    Sandbox(const Sandbox&) = delete;
    Sandbox& operator=(const Sandbox&) = delete;

    void Start();      // returns at once, while the process is still starting
    void WaitReady();  // starts it if need be
    void Kill();
    bool Running() const { return process != nullptr; }
    DWORD Id() const { return id; }

    // Copies a handle into the process with just the given rights. It is closed there.
    unsigned long long Give(HANDLE h, DWORD access);
    // Called now and then with the milliseconds passed: returns how long to wait at most before asking again, or a
    // negative number to end the process. wake (optional) makes it ask at once.
    using Patience = std::function<double(double ms)>;
    std::vector<unsigned char> Call(Op op, const Writer& request, const Patience& patience, HANDLE wake = nullptr);
    void Cancel();  // asks nicely; for use in a Patience

private:
    Role role;
    HANDLE process = nullptr, job = nullptr, map = nullptr, request = nullptr, reply = nullptr;
    DWORD id = 0;
    Channel* channel = nullptr;
    bool ready = false;
    std::vector<unsigned char> Wait(const Patience& patience, HANDLE wake);
};

// To be called first thing in a program that uses Sandbox. Returns -1 unless this process is meant to be a sandbox;
// otherwise it works until it is ended.
int SandboxMain();
void RemoveSandboxProfile();  // on uninstalling

// Inside a sandbox.
bool SandboxCancelled();
using Handler = void (*)(Op op, Reader& in, Writer& out);
DWORD StartPdf();  // loads PDFium; returns a Windows error
void HandlePdf(Op op, Reader& in, Writer& out);
void HandleOcr(Op op, Reader& in, Writer& out);
// Maps and closes a handle that was given to this process.
struct Pixels {
    unsigned char* bits;
    Pixels(unsigned long long handle, size_t bytes, bool write) {
        HANDLE h = HANDLE(handle);
        bits = static_cast<unsigned char*>(MapViewOfFile(h, write ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, bytes));
        CloseHandle(h);
    }
    ~Pixels() { if (bits) UnmapViewOfFile(bits); }
};
