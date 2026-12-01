#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <iostream>
#include <iomanip>
#include <sstream>
#include <winsock2.h>
#include <windows.h>
#include <vector>
#include <string>
#include <queue>
#include <atomic>
#include <chrono>
#include <algorithm>

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif

typedef struct MYSQL MYSQL;
typedef MYSQL* (*pfn_mysql_init)(MYSQL*);
typedef MYSQL* (*pfn_mysql_real_connect)(MYSQL*, const char*, const char*, const char*,
                                         const char*, unsigned int, const char*, unsigned long);
typedef int (*pfn_mysql_query)(MYSQL*, const char*);
typedef void (*pfn_mysql_close)(MYSQL*);
typedef const char* (*pfn_mysql_error)(MYSQL*);

struct Workload {
    int id;
    int reqCpu;
    int reqRamMb;
    int ipcDependencyId;

    bool operator<(const Workload& other) const {
        return (this->reqCpu + (this->reqRamMb / 64)) < (other.reqCpu + (other.reqRamMb / 64));
    }
};

struct WorkerNode {
    int id;
    int port;
    int totalCpu;
    int totalRamMb;
    int freeCpu;
    int freeRamMb;
    int activeWlId = 0;
    DWORD activeChildPid = 0;
    unsigned long completedCount = 0;
    unsigned long rejectedCount = 0;
    double cumulativeRttMs = 0.0;
    SOCKET persistentSock = INVALID_SOCKET;
    bool connected = false;
};

struct ClusterSharedState {
    std::priority_queue<Workload>* pq;
    std::vector<WorkerNode>* cluster;
    std::vector<std::pair<int, int>>* placementHistory;
};

struct WorkerThreadArg {
    ClusterSharedState* state;
    size_t workerIndex;
};

struct LockGuardCS {
    CRITICAL_SECTION* cs;
    explicit LockGuardCS(CRITICAL_SECTION* c) : cs(c) { EnterCriticalSection(cs); }
    ~LockGuardCS() { LeaveCriticalSection(cs); }
    LockGuardCS(const LockGuardCS&) = delete;
    LockGuardCS& operator=(const LockGuardCS&) = delete;
};

struct HostTelemetry {
    DWORD logicalCpus = 1;
    double cpuBusyPct = 0.0;
    unsigned long long totalPhysMb = 0;
    unsigned long long availPhysMb = 0;
    DWORD memLoadPct = 0;
};

const int ADJACENCY_MATRIX[3][3] = {
    {0, 1, 2},
    {1, 0, 1},
    {2, 1, 0}
};

namespace {

CRITICAL_SECTION gStateCs;
std::atomic<bool> gRunning{true};
std::atomic<int> gNextWorkloadId{1001};

HMODULE gMySqlDll = nullptr;
MYSQL* gMySqlConn = nullptr;
bool gDbReady = false;
pfn_mysql_init fn_mysql_init = nullptr;
pfn_mysql_real_connect fn_mysql_real_connect = nullptr;
pfn_mysql_query fn_mysql_query = nullptr;
pfn_mysql_close fn_mysql_close = nullptr;
pfn_mysql_error fn_mysql_error = nullptr;

ULONGLONG fileTimeToULL(const FILETIME& ft) {
    return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | static_cast<ULONGLONG>(ft.dwLowDateTime);
}

typedef BOOL(WINAPI* pfn_GetSystemTimes)(LPFILETIME, LPFILETIME, LPFILETIME);

HostTelemetry queryLiveHostTelemetry() {
    HostTelemetry t{};

    SYSTEM_INFO sysInfo{};
    GetSystemInfo(&sysInfo);
    t.logicalCpus = (sysInfo.dwNumberOfProcessors > 0) ? sysInfo.dwNumberOfProcessors : 1;

    MEMORYSTATUSEX memStatus{};
    memStatus.dwLength = sizeof(memStatus);
    if (GlobalMemoryStatusEx(&memStatus)) {
        t.totalPhysMb = static_cast<unsigned long long>(memStatus.ullTotalPhys / (1024ULL * 1024ULL));
        t.availPhysMb = static_cast<unsigned long long>(memStatus.ullAvailPhys / (1024ULL * 1024ULL));
        t.memLoadPct = memStatus.dwMemoryLoad;
    }

    HMODULE hKernel = GetModuleHandleA("kernel32.dll");
    pfn_GetSystemTimes fnGetSysTimes = hKernel
        ? reinterpret_cast<pfn_GetSystemTimes>(GetProcAddress(hKernel, "GetSystemTimes"))
        : nullptr;

    if (fnGetSysTimes) {
        FILETIME idle1{}, kernel1{}, user1{};
        FILETIME idle2{}, kernel2{}, user2{};
        if (fnGetSysTimes(&idle1, &kernel1, &user1)) {
            Sleep(80);
            if (fnGetSysTimes(&idle2, &kernel2, &user2)) {
                ULONGLONG idleDiff = fileTimeToULL(idle2) - fileTimeToULL(idle1);
                ULONGLONG kernDiff = fileTimeToULL(kernel2) - fileTimeToULL(kernel1);
                ULONGLONG userDiff = fileTimeToULL(user2) - fileTimeToULL(user1);
                ULONGLONG totalDiff = kernDiff + userDiff;
                if (totalDiff > 0 && totalDiff >= idleDiff) {
                    t.cpuBusyPct = 100.0 * static_cast<double>(totalDiff - idleDiff) / static_cast<double>(totalDiff);
                }
            }
        }
    } else {
        t.cpuBusyPct = static_cast<double>(t.memLoadPct);
    }

    return t;
}

std::vector<WorkerNode> buildClusterFromRealLaptop(const HostTelemetry& host) {
    unsigned long long poolRamMb = (host.availPhysMb > 512ULL) ? (host.availPhysMb / 2ULL) : 256ULL;
    if (poolRamMb > 4096ULL) poolRamMb = 4096ULL;

    int w1Ram = static_cast<int>(poolRamMb / 4ULL);
    int w2Ram = static_cast<int>(poolRamMb / 4ULL);
    int w3Ram = static_cast<int>(poolRamMb - static_cast<unsigned long long>(w1Ram + w2Ram));
    if (w1Ram < 64) w1Ram = 64;
    if (w2Ram < 64) w2Ram = 64;
    if (w3Ram < 128) w3Ram = 128;

    int totalLogical = static_cast<int>(host.logicalCpus);
    int w1Cpu = std::max(1, totalLogical / 4);
    int w2Cpu = std::max(1, totalLogical / 4);
    int w3Cpu = std::max(2, totalLogical - (w1Cpu + w2Cpu));

    return {
        {1, 9001, w1Cpu, w1Ram, w1Cpu, w1Ram},
        {2, 9002, w2Cpu, w2Ram, w2Cpu, w2Ram},
        {3, 9003, w3Cpu, w3Ram, w3Cpu, w3Ram}
    };
}

bool ensureAllocationLogsTable() {
    if (!gMySqlConn || !fn_mysql_query) return false;
    const char* createSql =
        "CREATE TABLE IF NOT EXISTS allocation_logs ("
        "  id INT AUTO_INCREMENT PRIMARY KEY,"
        "  workload_id INT NOT NULL,"
        "  dep_workload_id INT NOT NULL DEFAULT 0,"
        "  node_id INT NOT NULL,"
        "  req_cpu INT NOT NULL,"
        "  req_ram INT NOT NULL,"
        "  rtt_ms DOUBLE NOT NULL DEFAULT 0.0,"
        "  stage VARCHAR(32) NOT NULL,"
        "  status VARCHAR(32) NOT NULL,"
        "  worker_reply VARCHAR(255) NOT NULL,"
        "  created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP"
        ")";
    if (fn_mysql_query(gMySqlConn, createSql) != 0) {
        std::cerr << "[DBMS] Failed to ensure allocation_logs table: "
                  << (fn_mysql_error ? fn_mysql_error(gMySqlConn) : "query error") << "\n";
        return false;
    }
    return true;
}

bool loadMySqlRuntime() {
    SetDllDirectoryA("C:\\wamp64\\bin\\mysql\\mysql8.3.0\\bin");

    const char* candidatePaths[] = {
        "libmysql.dll",
        "C:\\wamp64\\bin\\mysql\\mysql8.3.0\\lib\\libmysql.dll",
        "C:\\Program Files\\bin\\libmysql.dll",
        "C:\\Program Files\\MySQL\\MySQL Workbench 8.0 CE\\swb\\router\\lib\\libmysql.dll",
        "C:\\Program Files\\MySQL\\MySQL Server 8.0\\lib\\libmysql.dll",
        "C:\\wamp64\\bin\\mysql\\mysql8.3.0\\bin\\libmysql.dll"
    };

    for (const char* path : candidatePaths) {
        gMySqlDll = LoadLibraryA(path);
        if (gMySqlDll) {
            std::cout << "[DBMS] Loaded DLL: " << path << "\n";
            break;
        }
    }

    if (!gMySqlDll) {
        std::cout << "[DBMS] libmysql.dll not loaded (GetLastError=" << GetLastError()
                  << "); running in memory-only mode.\n";
        return false;
    }

    fn_mysql_init = reinterpret_cast<pfn_mysql_init>(GetProcAddress(gMySqlDll, "mysql_init"));
    fn_mysql_real_connect = reinterpret_cast<pfn_mysql_real_connect>(GetProcAddress(gMySqlDll, "mysql_real_connect"));
    fn_mysql_query = reinterpret_cast<pfn_mysql_query>(GetProcAddress(gMySqlDll, "mysql_query"));
    fn_mysql_close = reinterpret_cast<pfn_mysql_close>(GetProcAddress(gMySqlDll, "mysql_close"));
    fn_mysql_error = reinterpret_cast<pfn_mysql_error>(GetProcAddress(gMySqlDll, "mysql_error"));

    if (!fn_mysql_init || !fn_mysql_real_connect || !fn_mysql_query || !fn_mysql_close || !fn_mysql_error) {
        std::cerr << "[DBMS] Failed to resolve MySQL symbols (check x86 vs x64 match).\n";
        FreeLibrary(gMySqlDll);
        gMySqlDll = nullptr;
        return false;
    }

    gMySqlConn = fn_mysql_init(nullptr);
    if (!gMySqlConn) return false;

    const char* dbUser = "root";
    const char* dbPass = "";
    const char* dbName = "resource_db";

    if (!fn_mysql_real_connect(gMySqlConn, "127.0.0.1", dbUser, dbPass, dbName, 3306, nullptr, 0)) {
        std::cerr << "[DBMS] MySQL connection skipped ("
                  << fn_mysql_error(gMySqlConn)
                  << ") -> memory-only mode.\n";
        fn_mysql_close(gMySqlConn);
        gMySqlConn = nullptr;
        return false;
    }

    if (!ensureAllocationLogsTable()) {
        fn_mysql_close(gMySqlConn);
        gMySqlConn = nullptr;
        return false;
    }

    gDbReady = true;
    std::cout << "[DBMS] Connected to MySQL database '" << dbName << "'.\n";
    return true;
}

void closeMySqlRuntime() {
    if (gMySqlConn && fn_mysql_close) {
        fn_mysql_close(gMySqlConn);
        gMySqlConn = nullptr;
    }
    if (gMySqlDll) {
        FreeLibrary(gMySqlDll);
        gMySqlDll = nullptr;
    }
    gDbReady = false;
}

std::string escapeSql(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\'' || c == '\\') out.push_back('\\');
        if (c != '\r' && c != '\n') out.push_back(c);
    }
    return out;
}

void logAllocationTxLocked(int wlId, int depWlId, int nodeId, int reqCpu, int reqRamMb,
                           double rttMs, const std::string& stage, const std::string& status,
                           const std::string& reply) {
    if (!gDbReady || !gMySqlConn || !fn_mysql_query) return;

    if (fn_mysql_query(gMySqlConn, "START TRANSACTION") != 0) {
        std::cerr << "\n[DBMS TX] START TRANSACTION failed for WL " << wlId << ": "
                  << (fn_mysql_error ? fn_mysql_error(gMySqlConn) : "unknown") << "\n> ";
        std::cerr.flush();
        return;
    }

    std::ostringstream sql;
    sql << "INSERT INTO allocation_logs "
        << "(workload_id, dep_workload_id, node_id, req_cpu, req_ram, rtt_ms, stage, status, worker_reply) VALUES ("
        << wlId << ", "
        << depWlId << ", "
        << nodeId << ", "
        << reqCpu << ", "
        << reqRamMb << ", "
        << std::fixed << std::setprecision(3) << rttMs << ", '"
        << escapeSql(stage) << "', '"
        << escapeSql(status) << "', '"
        << escapeSql(reply) << "')";

    if (fn_mysql_query(gMySqlConn, sql.str().c_str()) != 0) {
        std::string errMsg = fn_mysql_error ? fn_mysql_error(gMySqlConn) : "insert failed";
        fn_mysql_query(gMySqlConn, "ROLLBACK");
        std::cerr << "\n[DBMS TX] ROLLBACK on WL " << wlId << " (" << stage << "/" << status
                  << "): " << errMsg << "\n> ";
        std::cerr.flush();
        return;
    }

    if (fn_mysql_query(gMySqlConn, "COMMIT") != 0) {
        std::string errMsg = fn_mysql_error ? fn_mysql_error(gMySqlConn) : "commit failed";
        fn_mysql_query(gMySqlConn, "ROLLBACK");
        std::cerr << "\n[DBMS TX] COMMIT failed -> ROLLBACK on WL " << wlId << ": "
                  << errMsg << "\n> ";
        std::cerr.flush();
    }
}

int findNodeOfWorkloadLocked(int targetWlId, const std::vector<std::pair<int, int>>& placementHistory) {
    for (const auto& entry : placementHistory) {
        if (entry.first == targetWlId) return entry.second;
    }
    return -1;
}

int findClusterIndexByIdLocked(const std::vector<WorkerNode>& cluster, int nodeId) {
    for (size_t i = 0; i < cluster.size(); ++i) {
        if (cluster[i].id == nodeId) return static_cast<int>(i);
    }
    return -1;
}

bool isBestCandidateForWorkerLocked(const Workload& wl,
                                    size_t workerIndex,
                                    const std::vector<WorkerNode>& cluster,
                                    const std::vector<std::pair<int, int>>& placementHistory,
                                    bool allowFallback = true) {
    const WorkerNode& candidate = cluster[workerIndex];
    if (!candidate.connected || candidate.activeWlId != 0) return false;
    if (candidate.freeCpu < wl.reqCpu || candidate.freeRamMb < wl.reqRamMb) return false;

    int bestNodeIndex = -1;
    long long minRemainingCapacity = 100000000000LL;

    int requiredNodeId = -1;
    int parentClusterIdx = -1;

    if (wl.ipcDependencyId > 0) {
        int parentNodeId = findNodeOfWorkloadLocked(wl.ipcDependencyId, placementHistory);
        if (parentNodeId != -1) {
            requiredNodeId = parentNodeId;
            parentClusterIdx = findClusterIndexByIdLocked(cluster, parentNodeId);
        }
    }

    for (size_t i = 0; i < cluster.size(); ++i) {
        if (!cluster[i].connected || cluster[i].activeWlId != 0) continue;

        if (requiredNodeId != -1 && cluster[i].id != requiredNodeId) {
            if (parentClusterIdx >= 0 && parentClusterIdx < 3 && i < 3) {
                if (ADJACENCY_MATRIX[parentClusterIdx][i] > 1) {
                    continue;
                }
            }
        }

        if (cluster[i].freeCpu >= wl.reqCpu && cluster[i].freeRamMb >= wl.reqRamMb) {
            long long remCpu = static_cast<long long>(cluster[i].freeCpu - wl.reqCpu);
            long long remRam = static_cast<long long>(cluster[i].freeRamMb - wl.reqRamMb);
            long long leftoverScore = remCpu * 64LL + remRam;

            if (requiredNodeId != -1 && cluster[i].id == requiredNodeId) {
                leftoverScore -= 1;
            }

            if (leftoverScore < minRemainingCapacity) {
                minRemainingCapacity = leftoverScore;
                bestNodeIndex = static_cast<int>(i);
            }
        }
    }

    if (bestNodeIndex == -1 && requiredNodeId != -1 && allowFallback) {
        return isBestCandidateForWorkerLocked(wl, workerIndex, cluster, placementHistory, false);
    }

    return bestNodeIndex == static_cast<int>(workerIndex);
}

bool anyIdleNodeCanRunLocked(const Workload& wl, const std::vector<WorkerNode>& cluster) {
    for (const auto& n : cluster) {
        if (n.connected && n.activeWlId == 0 &&
            n.freeCpu >= wl.reqCpu && n.freeRamMb >= wl.reqRamMb) {
            return true;
        }
    }
    return false;
}

bool exceedsTotalClusterCapacityLocked(const Workload& wl, const std::vector<WorkerNode>& cluster) {
    for (const auto& n : cluster) {
        if (n.connected && n.totalCpu >= wl.reqCpu && n.totalRamMb >= wl.reqRamMb) {
            return false;
        }
    }
    return true;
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

std::string recvLine(SOCKET sock) {
    std::string line;
    char ch = '\0';
    while (true) {
        int n = recv(sock, &ch, 1, 0);
        if (n <= 0) return "";
        if (ch == '\n') break;
        if (ch != '\r') line.push_back(ch);
    }
    return line;
}

DWORD parsePidFromReply(const std::string& reply) {
    std::string key = "|PID=";
    size_t pos = reply.find(key);
    if (pos == std::string::npos) return 0;
    pos += key.size();
    size_t end = reply.find('|', pos);
    std::string val = (end == std::string::npos) ? reply.substr(pos) : reply.substr(pos, end - pos);
    return static_cast<DWORD>(std::strtoul(val.c_str(), nullptr, 10));
}

bool tryConnectLoopback(int port, SOCKET& outSock) {
    outSock = INVALID_SOCKET;
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) return false;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    addr.sin_port = htons(static_cast<u_short>(port));

    if (connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(sock);
        return false;
    }

    outSock = sock;
    return true;
}

bool connectWorker(WorkerNode& node) {
    if (node.connected && node.persistentSock != INVALID_SOCKET) return true;

    SOCKET sock = INVALID_SOCKET;
    if (!tryConnectLoopback(node.port, sock)) {
        node.connected = false;
        node.persistentSock = INVALID_SOCKET;
        return false;
    }

    node.persistentSock = sock;
    node.connected = true;
    return true;
}

void printClusterStatusLocked(const HostTelemetry& liveHost,
                              const std::vector<WorkerNode>& cluster,
                              size_t queuedCount) {
    int totalCpuAll = 0, usedCpuAll = 0;
    int totalRamAll = 0, usedRamAll = 0;

    std::cout << "\n--- Live Host (" << liveHost.logicalCpus << " CPUs, Busy: "
              << std::fixed << std::setprecision(1) << liveHost.cpuBusyPct
              << "%, Host RAM Free: " << liveHost.availPhysMb << "/" << liveHost.totalPhysMb
              << " MB | Queued: " << queuedCount << ") ---\n";

    for (const auto& n : cluster) {
        int usedCpu = n.totalCpu - n.freeCpu;
        int usedRam = n.totalRamMb - n.freeRamMb;
        totalCpuAll += n.totalCpu;
        usedCpuAll += usedCpu;
        totalRamAll += n.totalRamMb;
        usedRamAll += usedRam;

        double avgRtt = (n.completedCount > 0) ? (n.cumulativeRttMs / n.completedCount) : 0.0;
        std::cout << "Worker " << n.id << " (:" << n.port << ") ["
                  << (n.connected ? "ONLINE" : "OFFLINE") << "] "
                  << "CPU: " << usedCpu << "/" << n.totalCpu << " (" << n.freeCpu << " free) | "
                  << "RAM: " << usedRam << "/" << n.totalRamMb << " MB (" << n.freeRamMb << " free) | "
                  << "ActiveWL=" << n.activeWlId << " (PID=" << n.activeChildPid << ") | "
                  << "Done=" << n.completedCount << " | AvgRTT=" << std::setprecision(1) << avgRtt << "ms\n";
    }

    double cpuUtil = (totalCpuAll > 0) ? (100.0 * usedCpuAll / totalCpuAll) : 0.0;
    double ramUtil = (totalRamAll > 0) ? (100.0 * usedRamAll / totalRamAll) : 0.0;
    std::cout << "Pool Utilization -> CPU: " << std::setprecision(1) << cpuUtil
              << "% (" << usedCpuAll << "/" << totalCpuAll << ") | RAM: " << ramUtil
              << "% (" << usedRamAll << "/" << totalRamAll << " MB)\n";
    std::cout << "-----------------------------------------------------------------------\n";
}

DWORD WINAPI workerDispatcherProc(LPVOID param) {
    WorkerThreadArg* arg = static_cast<WorkerThreadArg*>(param);
    auto& pq = *arg->state->pq;
    auto& cluster = *arg->state->cluster;
    auto& placementHistory = *arg->state->placementHistory;
    size_t idx = arg->workerIndex;

    while (true) {
        Workload wl{};
        SOCKET sock = INVALID_SOCKET;
        int workerId = 0;
        int workerPort = 0;
        bool needConnect = false;
        bool claimed = false;

        {
            LockGuardCS lock(&gStateCs);
            WorkerNode& node = cluster[idx];
            workerId = node.id;
            workerPort = node.port;
            needConnect = (!node.connected || node.persistentSock == INVALID_SOCKET) && (node.activeWlId == 0);
        }

        if (needConnect && gRunning.load()) {
            SOCKET connectedSock = INVALID_SOCKET;
            bool ok = tryConnectLoopback(workerPort, connectedSock);
            LockGuardCS lock(&gStateCs);
            WorkerNode& node = cluster[idx];
            if (ok && gRunning.load() && !node.connected && node.persistentSock == INVALID_SOCKET) {
                node.persistentSock = connectedSock;
                node.connected = true;
            } else if (connectedSock != INVALID_SOCKET) {
                closesocket(connectedSock);
            }
        }

        {
            LockGuardCS lock(&gStateCs);
            WorkerNode& node = cluster[idx];

            if (node.connected && node.activeWlId == 0 && !pq.empty()) {
                Workload topWl = pq.top();
                if (exceedsTotalClusterCapacityLocked(topWl, cluster)) {
                    pq.pop();
                    node.rejectedCount++;
                    logAllocationTxLocked(topWl.id, topWl.ipcDependencyId, workerId,
                                          topWl.reqCpu, topWl.reqRamMb, 0.0,
                                          "DISPATCHED", "REJECTED", "Exceeds total worker capacity");
                    std::cout << "\n[REJECTED] WL " << topWl.id << " (CPU=" << topWl.reqCpu
                              << ", RAM=" << topWl.reqRamMb << " MB) exceeds worker pool limits.\n> ";
                    std::cout.flush();
                } else {
                    std::vector<Workload> skipped;
                    Workload chosen{};
                    bool foundRunnable = false;

                    while (!pq.empty()) {
                        Workload cand = pq.top();
                        pq.pop();
                        if (anyIdleNodeCanRunLocked(cand, cluster)) {
                            chosen = cand;
                            foundRunnable = true;
                            break;
                        }
                        skipped.push_back(cand);
                    }

                    for (const auto& item : skipped) {
                        pq.push(item);
                    }

                    if (foundRunnable) {
                        if (isBestCandidateForWorkerLocked(chosen, idx, cluster, placementHistory, true)) {
                            wl = chosen;
                            node.freeCpu -= wl.reqCpu;
                            node.freeRamMb -= wl.reqRamMb;
                            node.activeWlId = wl.id;
                            node.activeChildPid = 0;
                            placementHistory.push_back({wl.id, node.id});
                            sock = node.persistentSock;
                            claimed = true;

                            logAllocationTxLocked(wl.id, wl.ipcDependencyId, workerId,
                                                  wl.reqCpu, wl.reqRamMb, 0.0,
                                                  "DISPATCHED", "OK", "Sent to worker");
                        } else {
                            pq.push(chosen);
                        }
                    }
                }
            }
        }

        if (!claimed) {
            if (!gRunning.load()) break;
            Sleep(25);
            continue;
        }

        std::string payload = "SUBMIT|WL=" + std::to_string(wl.id) +
                              "|CPU=" + std::to_string(wl.reqCpu) +
                              "|RAM=" + std::to_string(wl.reqRamMb) + "\n";

        auto tStart = std::chrono::steady_clock::now();
        bool sentOk = sendAll(sock, payload);
        std::string reply = sentOk ? recvLine(sock) : "";
        auto tEnd = std::chrono::steady_clock::now();
        double rttMs = std::chrono::duration<double, std::milli>(tEnd - tStart).count();

        {
            LockGuardCS lock(&gStateCs);
            WorkerNode& node = cluster[idx];
            node.freeCpu += wl.reqCpu;
            node.freeRamMb += wl.reqRamMb;
            node.activeWlId = 0;
            node.activeChildPid = 0;

            if (!sentOk || reply.empty() || reply.rfind("OK|", 0) != 0) {
                if (node.persistentSock != INVALID_SOCKET) {
                    closesocket(node.persistentSock);
                    node.persistentSock = INVALID_SOCKET;
                }
                node.connected = false;
                logAllocationTxLocked(wl.id, wl.ipcDependencyId, workerId,
                                      wl.reqCpu, wl.reqRamMb, rttMs,
                                      "COMPLETED", "ERR", reply.empty() ? "Socket/Worker error" : reply);
                std::cerr << "\n[CN ERROR] Worker " << workerId << " dropped WL " << wl.id
                          << ". Capacity released.\n> ";
                std::cerr.flush();
                continue;
            }

            DWORD pid = parsePidFromReply(reply);
            node.activeChildPid = pid;
            node.completedCount++;
            node.cumulativeRttMs += rttMs;

            logAllocationTxLocked(wl.id, wl.ipcDependencyId, workerId,
                                  wl.reqCpu, wl.reqRamMb, rttMs,
                                  "COMPLETED", "OK", reply);

            std::cout << "\n[DONE] WL " << wl.id << " -> Worker " << workerId
                      << " (:" << workerPort << ") | RTT=" << std::fixed
                      << std::setprecision(2) << rttMs << " ms | " << reply << "> ";
            std::cout.flush();
            node.activeChildPid = 0;
        }
    }

    return 0;
}

} // namespace

int main() {
    InitializeCriticalSection(&gStateCs);
    loadMySqlRuntime();

    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        std::cerr << "[MASTER] WSAStartup failed.\n";
        closeMySqlRuntime();
        DeleteCriticalSection(&gStateCs);
        return 1;
    }

    HostTelemetry initialHost = queryLiveHostTelemetry();
    std::cout << "[OS TELEMETRY] Logical CPUs: " << initialHost.logicalCpus
              << " | Live CPU Busy: " << std::fixed << std::setprecision(1) << initialHost.cpuBusyPct << "%"
              << " | Physical RAM: " << initialHost.availPhysMb << " MB free / "
              << initialHost.totalPhysMb << " MB total\n";

    std::vector<WorkerNode> cluster = buildClusterFromRealLaptop(initialHost);

    for (auto& node : cluster) {
        connectWorker(node);
        std::cout << "[CN] Worker " << node.id << " (127.0.0.1:" << node.port << ") ["
                  << (node.connected ? "ONLINE" : "OFFLINE") << "] -> "
                  << node.totalCpu << " CPU, " << node.totalRamMb << " MB RAM\n";
    }

    std::vector<std::pair<int, int>> placementHistory;
    std::priority_queue<Workload> pq;

    ClusterSharedState sharedState{&pq, &cluster, &placementHistory};
    std::vector<HANDLE> workerThreads;
    std::vector<WorkerThreadArg> threadArgs(cluster.size());

    for (size_t i = 0; i < cluster.size(); ++i) {
        threadArgs[i] = WorkerThreadArg{&sharedState, i};
        HANDLE h = CreateThread(nullptr, 0, workerDispatcherProc, &threadArgs[i], 0, nullptr);
        if (h) workerThreads.push_back(h);
    }

    std::cout << "\nLive Commands (No hardcoded dummy workloads):\n"
              << "  submit <cpu> <ram_mb> [dep_wl_id]   -> Queue a live workload\n"
              << "  sample                             -> Create workload from live laptop CPU/RAM load\n"
              << "  status                             -> Show real host + worker pool status\n"
              << "  quit                               -> Shutdown cleanly\n\n";

    std::string line;
    while (gRunning.load()) {
        std::cout << "> ";
        if (!std::getline(std::cin, line)) break;

        std::istringstream iss(line);
        std::string cmd;
        iss >> cmd;
        if (cmd.empty()) continue;

        if (cmd == "quit" || cmd == "exit") {
            gRunning.store(false);
            break;
        } else if (cmd == "status") {
            HostTelemetry snap = queryLiveHostTelemetry();
            LockGuardCS lock(&gStateCs);
            printClusterStatusLocked(snap, cluster, pq.size());
        } else if (cmd == "sample") {
            HostTelemetry snap = queryLiveHostTelemetry();
            int sampledCpu = std::max(1, static_cast<int>((snap.cpuBusyPct / 100.0) * snap.logicalCpus / 2.0));
            if (sampledCpu > static_cast<int>(snap.logicalCpus / 2)) {
                sampledCpu = std::max(1, static_cast<int>(snap.logicalCpus / 2));
            }
            int sampledRamMb = std::max(32, static_cast<int>(std::min<unsigned long long>(256ULL, snap.availPhysMb / 16ULL)));

            int newId = gNextWorkloadId.fetch_add(1);
            {
                LockGuardCS lock(&gStateCs);
                pq.push({newId, sampledCpu, sampledRamMb, 0});
            }
            std::cout << "[SAMPLED HOST] Queued WL " << newId << " (CPU=" << sampledCpu
                      << ", RAM=" << sampledRamMb << " MB) from live "
                      << std::fixed << std::setprecision(1) << snap.cpuBusyPct
                      << "% CPU / " << snap.availPhysMb << " MB free RAM.\n";
        } else if (cmd == "submit") {
            int cpu = 0, ramMb = 0, dep = 0;
            if (!(iss >> cpu >> ramMb) || cpu <= 0 || ramMb <= 0) {
                std::cout << "Usage: submit <cpu> <ram_mb> [dep_wl_id]\n";
                continue;
            }
            if (iss >> dep) { /* optional dependency */ }

            int newId = gNextWorkloadId.fetch_add(1);
            {
                LockGuardCS lock(&gStateCs);
                pq.push({newId, cpu, ramMb, dep});
            }
            std::cout << "[QUEUED] WL " << newId << " (CPU=" << cpu << ", RAM=" << ramMb
                      << " MB, DEP=" << dep << ")\n";
        } else {
            std::cout << "Unknown command. Use: submit <cpu> <ram_mb> [dep_wl_id], sample, status, quit\n";
        }
    }

    gRunning.store(false);
    if (!workerThreads.empty()) {
        WaitForMultipleObjects(static_cast<DWORD>(workerThreads.size()), workerThreads.data(), TRUE, INFINITE);
        for (HANDLE h : workerThreads) {
            CloseHandle(h);
        }
    }

    for (auto& node : cluster) {
        if (node.persistentSock != INVALID_SOCKET) {
            if (node.connected) {
                sendAll(node.persistentSock, "QUIT\n");
                recvLine(node.persistentSock);
            }
            closesocket(node.persistentSock);
            node.persistentSock = INVALID_SOCKET;
            node.connected = false;
        }
    }

    WSACleanup();
    closeMySqlRuntime();
    DeleteCriticalSection(&gStateCs);
    return 0;
}