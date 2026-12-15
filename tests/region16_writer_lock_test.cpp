#include "../examples/region16/region16_writer_lock.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using storam::prototype::WriterLock;
namespace fs = std::filesystem;

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct Child {
    HANDLE handle;
    ~Child() {
        if (WaitForSingleObject(handle, 0) == WAIT_TIMEOUT) {
            TerminateProcess(handle, 100);
            WaitForSingleObject(handle, 10000);
        }
        CloseHandle(handle);
    }
};

void expect_locked(const fs::path& manifest) {
    try { WriterLock rejected(manifest); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("live or legacy writer marker was not respected");
}

int wmain(int argc, wchar_t** argv) try {
    if (argc == 3) {
        const fs::path manifest(argv[2]);
        WriterLock lock(manifest);
        std::ofstream signal(manifest.parent_path() / "child-ready");
        signal.put('1');
        signal.close();
        check(signal.good(), "could not signal readiness");
        Sleep(INFINITE);
        return 1;
    }
    check(argc == 2, "expected native CTest fixture base");
    const auto fixture = fs::path(argv[1]) /
        (L"region16-writer-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(GetTickCount64()));
    check(fs::create_directory(fixture), "fixture path already exists");
    const auto manifest = fixture / "fresh.region";
    auto sentinel = manifest;
    sentinel += L".writer";
    const auto executable = fs::absolute(argv[0]).wstring();
    std::wstring command = L"\"" + executable + L"\" hold \"" + manifest.wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    check(CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
                         CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) != 0,
          "could not launch writer fixture");
    CloseHandle(process.hThread);
    Child child{process.hProcess};
    bool ready = false;
    for (unsigned i = 0; i < 200; ++i) {
        check(WaitForSingleObject(child.handle, 0) == WAIT_TIMEOUT,
              "fixture writer exited before readiness");
        if (fs::is_regular_file(fixture / "child-ready")) { ready = true; break; }
        Sleep(25);
    }
    check(ready, "fixture writer never acquired lock");
    expect_locked(manifest);
    check(TerminateProcess(child.handle, 99) != 0 &&
          WaitForSingleObject(child.handle, 10000) == WAIT_OBJECT_0,
          "fixture writer did not terminate");
    check(!fs::exists(sentinel) && !fs::exists(manifest),
          "termination stranded a lock or produced a false manifest");
    { WriterLock recovered(manifest); }
    check(!fs::exists(sentinel), "normal lock close stranded a marker");

    // Old executables use durable CREATE_NEW sentinels. Never adopt or unlink one.
    { std::ofstream legacy(sentinel); legacy << "legacy"; check(legacy.good(), "legacy fixture"); }
    expect_locked(manifest);
    std::ifstream legacy(sentinel);
    std::string bytes;
    legacy >> bytes;
    check(bytes == "legacy", "legacy sentinel changed");
    std::cout << "PASS: live holder, process termination, reacquisition, legacy marker\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
