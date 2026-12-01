#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <iostream>
#include <vector>
#include <cstddef>
#include <winsock2.h>
#include <windows.h>
#include <cstdlib>
#include <cstring>
#include <string>
#include <chrono>

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif

namespace {

bool parseField(const std::string& msg, const std::string& key, std::string& outVal) {
    std::string token = key + "=";
    size_t pos = msg.find(token);
    if (pos == std::string::npos) return false;
    pos += token.size();
    size_t end = msg.find('|', pos);
    if (end == std::string::npos) end = msg.find('\n', pos);
    outVal = (end == std::string::npos) ? msg.substr(pos) : msg.substr(pos, end - pos);
    return true;
}

std::string recvLine(SOCKET sock) {
    std::string line;
    char ch = '\0';
    while (true) {
        int n = recv(sock, &ch, 1, 0);
        if (n <= 0) break;
        if (ch == '\n') break;
        if (ch != '\r') line.push_back(ch);
    }
    return line;
}

bool sendAll(SOCKET sock, const std::string& data) {
    size_t totalSent = 0;
    while (totalSent < data.size()) {
        int sent = send(sock, data.c_str() + totalSent, static_cast<int>(data.size() - totalSent), 0);
        if (sent == SOCKET_ERROR) return false;
        totalSent += static_cast<size_t>(sent);
    }
    return true;
}

// Performs real CPU compute and allocates real ramMb megabytes via VirtualAlloc
int runChildWorkload(int wlId, int cpuUnits, int ramMb) {
    if (cpuUnits < 1) cpuUnits = 1;
    if (ramMb < 1) ramMb = 1;

    // Cap single child test allocation safely at 1024 MB so OS stays responsive
    int safeRamMb = (ramMb > 1024) ? 1024 : ramMb;
    SIZE_T allocBytes = static_cast<SIZE_T>(safeRamMb) * 1024ULL * 1024ULL;

    volatile unsigned char* memBlock = static_cast<volatile unsigned char*>(
        VirtualAlloc(nullptr, allocBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));

    if (!memBlock) {
        std::cerr << "[OS_CHILD] VirtualAlloc failed for WL " << wlId
                  << " (" << safeRamMb << " MB), err=" << GetLastError() << "\n";
        return 2;
    }

    for (SIZE_T off = 0; off < allocBytes; off += 4096ULL) {
        memBlock[off] = static_cast<unsigned char>((wlId + off) & 0xFF);
    }

    volatile unsigned long long acc = 1ULL;
    const unsigned long long iterations = static_cast<unsigned long long>(cpuUnits) * 25000000ULL;
    for (unsigned long long i = 1; i <= iterations; ++i) {
        acc = (acc * 1315423911ULL) ^ (i + static_cast<unsigned long long>(wlId));
    }

    VirtualFree(const_cast<unsigned char*>(memBlock), 0, MEM_RELEASE);
    return 0;
}

bool spawnRealChildProcess(const std::string& exePath, int wlId, int cpuUnits, int ramMb,
                            DWORD& outPid, DWORD& outExitCode, double& outExecMs) {
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));

    std::string cmdLine = "\"" + exePath + "\" --child " +
                          std::to_string(wlId) + " " +
                          std::to_string(cpuUnits) + " " +
                          std::to_string(ramMb);
    std::vector<char> buf(cmdLine.begin(), cmdLine.end());
    buf.push_back('\0');

    auto t0 = std::chrono::steady_clock::now();
    BOOL ok = CreateProcessA(
        exePath.c_str(),
        buf.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi
    );

    if (!ok) {
        outPid = 0;
        outExitCode = GetLastError();
        outExecMs = 0.0;
        return false;
    }

    outPid = pi.dwProcessId;
    WaitForSingleObject(pi.hProcess, INFINITE);
    auto t1 = std::chrono::steady_clock::now();

    outExitCode = 0;
    GetExitCodeProcess(pi.hProcess, &outExitCode);
    outExecMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

std::string getCurrentExePath() {
    char path[MAX_PATH] = {0};
    DWORD len = GetModuleFileNameA(nullptr, path, MAX_PATH);
    return (len > 0) ? std::string(path, len) : std::string("worker.exe");
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc >= 5 && std::string(argv[1]) == "--child") {
        int wlId = std::atoi(argv[2]);
        int cpuUnits = std::atoi(argv[3]);
        int ramMb = std::atoi(argv[4]);
        return runChildWorkload(wlId, cpuUnits, ramMb);
    }

    int port = 9001;
    int workerId = 1;
    if (argc >= 2) {
        port = std::atoi(argv[1]);
        workerId = (argc >= 3) ? std::atoi(argv[2]) : (port - 9000);
    }

    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        std::cerr << "[WORKER " << workerId << "] WSAStartup failed.\n";
        return 1;
    }

    SOCKET serverSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (serverSocket == INVALID_SOCKET) {
        std::cerr << "[WORKER " << workerId << "] Socket creation failed.\n";
        WSACleanup();
        return 1;
    }

    int opt = 1;
    setsockopt(serverSocket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in serverAddr{};
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_addr.s_addr = inet_addr("127.0.0.1");
    serverAddr.sin_port = htons(static_cast<u_short>(port));

    if (bind(serverSocket, reinterpret_cast<sockaddr*>(&serverAddr), sizeof(serverAddr)) == SOCKET_ERROR) {
        std::cerr << "[WORKER " << workerId << "] Bind failed on port " << port << ".\n";
        closesocket(serverSocket);
        WSACleanup();
        return 1;
    }

    if (listen(serverSocket, 16) == SOCKET_ERROR) {
        std::cerr << "[WORKER " << workerId << "] Listen failed.\n";
        closesocket(serverSocket);
        WSACleanup();
        return 1;
    }

    std::string exePath = getCurrentExePath();
    std::cout << "[WORKER " << workerId << "] Real-time daemon listening on 127.0.0.1:" << port << "\n";

    while (true) {
        sockaddr_in clientAddr{};
        int clientAddrSize = sizeof(clientAddr);
        SOCKET clientSocket = accept(serverSocket, reinterpret_cast<sockaddr*>(&clientAddr), &clientAddrSize);
        if (clientSocket == INVALID_SOCKET) continue;

        std::string line;
        while (!(line = recvLine(clientSocket)).empty()) {
            if (line == "PING") {
                sendAll(clientSocket, "PONG|WORKER=" + std::to_string(workerId) + "\n");
                continue;
            }
            if (line == "QUIT") {
                sendAll(clientSocket, "BYE|WORKER=" + std::to_string(workerId) + "\n");
                break;
            }

            std::string wlStr = "0", cpuStr = "1", ramStr = "64";
            parseField(line, "WL", wlStr);
            parseField(line, "CPU", cpuStr);
            parseField(line, "RAM", ramStr);

            int wlId = std::atoi(wlStr.c_str());
            int cpuUnits = std::atoi(cpuStr.c_str());
            int ramMb = std::atoi(ramStr.c_str());

            DWORD pid = 0, exitCode = 0;
            double execMs = 0.0;
            bool ok = spawnRealChildProcess(exePath, wlId, cpuUnits, ramMb, pid, exitCode, execMs);

            std::string reply;
            if (ok && exitCode == 0) {
                reply = "OK|WORKER=" + std::to_string(workerId) +
                        "|WL=" + std::to_string(wlId) +
                        "|PID=" + std::to_string(pid) +
                        "|EXEC_MS=" + std::to_string(execMs) +
                        "|EXIT=" + std::to_string(exitCode) + "\n";
                std::cout << "[WORKER " << workerId << "] WL=" << wlId
                          << " PID=" << pid << " RAM_MB=" << ramMb
                          << " EXEC=" << execMs << " ms\n";
            } else if (ok) {
                reply = "ERR|WORKER=" + std::to_string(workerId) +
                        "|WL=" + std::to_string(wlId) +
                        "|PID=" + std::to_string(pid) +
                        "|EXIT=" + std::to_string(exitCode) + "\n";
                std::cerr << "[WORKER " << workerId << "] WL=" << wlId
                          << " child exited with code " << exitCode << "\n";
            } else {
                reply = "ERR|WORKER=" + std::to_string(workerId) +
                        "|WL=" + std::to_string(wlId) +
                        "|WINERR=" + std::to_string(exitCode) + "\n";
            }
            sendAll(clientSocket, reply);
        }

        closesocket(clientSocket);
    }

    closesocket(serverSocket);
    WSACleanup();
    return 0;
}