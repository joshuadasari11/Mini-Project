# ⚙️ Resource Engine: A Mini Cluster Scheduler for Windows

> A master/worker workload scheduler written in C++ that turns one laptop into a simulated 3-node cluster. The master queues jobs, picks the best worker for each, and the workers run them as **real OS processes** that really consume CPU and RAM. Every placement is optionally logged to MySQL.

Built with the Win32 API, Winsock TCP sockets, and a dynamically loaded MySQL client. No frameworks.

---

## 📑 Table of Contents

1. [What it does](#-what-it-does)
2. [Architecture](#-architecture)
3. [Scheduling logic](#-scheduling-logic)
4. [Wire protocol](#-wire-protocol)
5. [Repository contents](#-repository-contents)
6. [Requirements](#-requirements)
7. [Build](#-build)
8. [Run](#-run)
9. [Master commands](#-master-commands)
10. [Database logging](#-database-logging)
11. [Sample session](#-sample-session)
12. [Known limitations](#-known-limitations)
13. [Ideas for next steps](#-ideas-for-next-steps)
14. [Team](#-team)

---

## 🎯 What it does

- **Builds a cluster from your real hardware.** The master reads logical CPU count and free RAM from Windows, then divides about half of the free RAM (capped at 4 GB) and the CPUs across three workers.
- **Queues workloads** that you submit by hand (`submit`) or generate from the laptop's current load (`sample`).
- **Places each workload** using a best-fit strategy, and respects dependencies between workloads, so a job that needs to talk to an earlier job lands on or near the same node.
- **Executes jobs for real.** A worker spawns a child process that commits memory with `VirtualAlloc` and burns CPU in a tight loop, so you can watch Task Manager react.
- **Tracks health and performance:** online/offline status, round-trip time per job, completed counts, and pool utilization.
- **Logs every dispatch and completion** to MySQL inside a transaction. If no database is available, it runs in memory-only mode.

---

## 🏗 Architecture

```
                         ┌──────────────────────────────────┐
   you type commands ──► │            master.exe            │
   (submit / status …)   │                                  │
                         │  priority queue  ◄── submit/sample
                         │        │                         │
                         │   3 dispatcher threads           │
                         │   (one per worker, shared lock)  │
                         └───┬──────────┬──────────┬────────┘
                    TCP :9001│   :9002  │   :9003  │      (persistent sockets,
                             ▼          ▼          ▼       127.0.0.1)
                       ┌─────────┐ ┌─────────┐ ┌─────────┐
                       │worker 1 │ │worker 2 │ │worker 3 │
                       └────┬────┘ └────┬────┘ └────┬────┘
                            │ CreateProcess (--child) │
                            ▼           ▼           ▼
                       real OS child processes: allocate RAM + burn CPU

          master ──(optional)──► MySQL `resource_db.allocation_logs`
```

| Component | File | Responsibility |
|---|---|---|
| **Master** | `master.cpp` | Telemetry, queueing, placement decisions, worker connections, DB logging, command shell |
| **Worker** | `worker.cpp` | TCP daemon that receives `SUBMIT` requests and runs each in a child process |

The same `worker.exe` binary plays two roles. Started normally it is a daemon, and started with `--child` it is the short-lived process that does the actual work.

---

## 🧠 Scheduling logic

**1. Queue order.** Workloads sit in a priority queue ranked by a size score of `CPU + RAM_MB / 64`, so **heavier jobs are served first**.

**2. Runnable check.** The dispatcher scans the queue for the first job that at least one idle worker can fit right now, and puts skipped jobs back.

**3. Admission control.** A job larger than the biggest worker's *total* capacity can never run, so it is **rejected** immediately and logged.

**4. Best-fit placement.** Among idle workers that fit, the one that would have the *least leftover* capacity is chosen (`leftover = CPU_left × 64 + RAM_left`). This packs jobs tightly and keeps larger gaps free for later.

**5. Dependency awareness (IPC).** If a job names a dependency (`dep_wl_id`), the master finds the worker that ran the parent and consults a topology matrix:

```
        W1  W2  W3
   W1 [  0   1   2 ]
   W2 [  1   0   1 ]
   W3 [  2   1   0 ]
```

Workers more than one hop from the parent are skipped, and the parent's own node gets a small preference. If nothing suitable is free, the scheduler falls back to ordinary best-fit.

**6. One job per worker at a time.** A worker with an active workload is not offered another, and its resources are released on completion or failure.

---

## 📡 Wire protocol

Plain text over TCP, one message per line, fields separated by `|`.

| Direction | Message | Meaning |
|---|---|---|
| Master → Worker | `SUBMIT\|WL=<id>\|CPU=<n>\|RAM=<mb>` | Run a workload |
| Master → Worker | `PING` | Liveness check |
| Master → Worker | `QUIT` | Clean shutdown of the connection |
| Worker → Master | `OK\|WORKER=<n>\|WL=<id>\|PID=<pid>\|EXEC_MS=<ms>\|EXIT=0` | Success |
| Worker → Master | `ERR\|WORKER=<n>\|WL=<id>\|PID=<pid>\|EXIT=<code>` | Child failed |
| Worker → Master | `ERR\|…\|WINERR=<code>` | Could not start the child |
| Worker → Master | `PONG\|WORKER=<n>` / `BYE\|WORKER=<n>` | Replies to `PING` / `QUIT` |

If a worker errors or the socket drops, the master releases the reserved capacity, marks the node offline, and logs the failure.

---

## 📁 Repository contents

| Item | Description |
|---|---|
| `master.cpp` | Scheduler source |
| `worker.cpp` | Worker daemon and child-workload source |
| `master.exe`, `worker.exe` | Prebuilt Windows binaries |
| `libmysql.dll`, `libmysql.a` | MySQL C client library and import library |
| `libssl-3-x64.dll`, `libcrypto-3-x64.dll`, `libprotobuf*.dll`, `krb5/sasl/gssapi` DLLs, `jemalloc.dll`, `fido2.dll`, etc. | Dependencies the MySQL client needs at runtime |

> 💡 Keep the DLLs next to `master.exe`. The master loads `libmysql.dll` at runtime and falls back to memory-only mode if it can't be found.

---

## 🧩 Requirements

- **Windows** (the code uses Win32 and Winsock directly, so it will not compile on Linux or macOS)
- A **64-bit** C++ compiler. MinGW-w64 (`g++`) or MSVC both work in principle
- *(Optional)* **MySQL / MariaDB** on `127.0.0.1:3306`, for example through WampServer

---

## 🔨 Build

Prebuilt `.exe` files are included. To rebuild from source, these commands should work with MinGW-w64:

```bash
g++ -std=c++17 -O2 master.cpp -o master.exe -lws2_32
g++ -std=c++17 -O2 worker.cpp -o worker.exe -lws2_32
```

With MSVC (Developer Command Prompt):

```bat
cl /EHsc /std:c++17 master.cpp
cl /EHsc /std:c++17 worker.cpp
```

The MySQL library is loaded dynamically with `LoadLibrary`, so nothing needs linking for it. Make sure the DLL architecture matches your build (x64 with x64).

---

## ▶️ Run

Open **four terminals** in the project folder.

```bat
:: Terminals 1-3: start the workers first
worker.exe 9001 1
worker.exe 9002 2
worker.exe 9003 3

:: Terminal 4: start the master
master.exe
```

Worker arguments are `<port> [worker_id]`. If the ID is omitted it defaults to `port − 9000`. The master expects workers on ports **9001, 9002 and 9003**. If a worker isn't running yet, its node shows as `OFFLINE` and the master keeps retrying the connection.

---

## ⌨️ Master commands

| Command | Description |
|---|---|
| `submit <cpu> <ram_mb> [dep_wl_id]` | Queue a workload, optionally depending on an earlier workload's ID |
| `sample` | Queue a workload sized from the laptop's current CPU load and free RAM |
| `status` | Print live host telemetry, each worker's state, and pool utilization |
| `quit` | Stop dispatchers, tell workers to disconnect, close the DB, and exit |

Workload IDs start at **1001** and count upward.

`status` shows, per worker: online/offline, CPU and RAM used vs total, the active workload and its child PID, the number completed, and average round-trip time.

---

## 🗄 Database logging

Logging is optional. On startup the master tries to connect with:

| Setting | Value |
|---|---|
| Host / Port | `127.0.0.1` : `3306` |
| User / Password | `root` / *(empty)* |
| Database | `resource_db` |

Create the database first:

```sql
CREATE DATABASE IF NOT EXISTS resource_db;
```

The `allocation_logs` table is created automatically:

| Column | Meaning |
|---|---|
| `workload_id`, `dep_workload_id` | The job and its dependency (0 if none) |
| `node_id` | Worker that handled it |
| `req_cpu`, `req_ram` | Requested resources |
| `rtt_ms` | Round-trip time to the worker |
| `stage` | `DISPATCHED` or `COMPLETED` |
| `status` | `OK`, `ERR`, or `REJECTED` |
| `worker_reply`, `created_at` | Raw reply and timestamp |

Each row is written in its own transaction (`START TRANSACTION` → `INSERT` → `COMMIT`, with `ROLLBACK` on error).

Useful queries:

```sql
-- Average round-trip time per worker
SELECT node_id, ROUND(AVG(rtt_ms), 2) AS avg_rtt
FROM allocation_logs WHERE stage = 'COMPLETED' AND status = 'OK'
GROUP BY node_id;

-- Rejected or failed jobs
SELECT * FROM allocation_logs WHERE status IN ('REJECTED', 'ERR');
```

---

## 🖥 Sample session

```text
> submit 2 256
[QUEUED] WL 1001 (CPU=2, RAM=256 MB, DEP=0)
> submit 1 128 1001
[QUEUED] WL 1002 (CPU=1, RAM=128 MB, DEP=1001)
> status
> sample
[DONE] WL 1001 -> Worker 3 (:9003) | RTT=… ms | OK|WORKER=3|WL=1001|PID=…
```

Exact numbers depend on your hardware. The output above is illustrative.

---

## ⚠️ Known limitations

- **Windows only.** Win32 and Winsock APIs are used directly.
- **Local simulation.** All "nodes" are processes on `127.0.0.1`. There is no real networking between machines.
- **Fixed topology.** The cluster is exactly three workers on ports 9001–9003, and the adjacency matrix is hard-coded.
- **One job per worker at a time**, so concurrency equals the number of workers.
- **Hard-coded settings.** The database credentials and WampServer paths are compiled in. Change them in `master.cpp` for your setup.
- **Safety cap.** A single child allocates at most 1024 MB, even if more is requested.
- **No authentication or encryption** on the worker sockets. They listen on loopback only.
- **Dependencies are best-effort.** A job is not held back until its parent finishes. Only placement is influenced.
- **Large binaries committed.** `.exe` and `.dll` files are tracked in Git, which bloats the repo.

---

## 🛣 Ideas for next steps

- [ ] Read DB credentials and worker ports from a config file or environment variables
- [ ] Support any number of workers and a configurable topology
- [ ] Enforce dependency ordering so a child job waits for its parent
- [ ] Allow several concurrent jobs per worker
- [ ] Add priorities, deadlines, and retries for failed jobs
- [ ] Add a CMake or Makefile build and move binaries to GitHub Releases
- [ ] Build a small dashboard on top of the `allocation_logs` table

---

## 👥 Team

**Team 4**

| Name | Role |
|---|---|
| _Your name_ | _e.g. Scheduler logic_ |
| _Teammate_ | _e.g. Worker / networking_ |
| _Teammate_ | _e.g. Database_ |

---

## 📄 License

Add a license of your choice before publishing.
