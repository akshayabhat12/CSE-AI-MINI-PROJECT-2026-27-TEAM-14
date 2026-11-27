# Locking rules (E1) - review every pull request against these

## Shared data and who protects it
| Data | Protected by | Notes |
|---|---|---|
| Gold/Silver queues, streak counter, stop flag (`Scheduler`) | `m_` mutex + condition variable `cv_` | workers sleep on `cv_` until work arrives |
| Number of free queue slots | `std::counting_semaphore slots_` | `submit()` uses `try_acquire()` (never blocks; full = 503); `next()` releases |
| Chunk cache (`LruCache`) | one `std::mutex` **per shard** (8 shards) | a read moves the item to the front, so reads take the exclusive lock |
| Cache data returned to readers | `shared_ptr<const Bytes>` | data stays valid while a worker is sending it even if the cache evicts it |
| Token bucket (`TokenBucket`) | `m_` mutex + `cv_` | Gold/Silver share counters live under the same mutex |
| Metrics queue (`DbWriter`) | `qm_` mutex + `qcv_` | bounded; oldest row dropped when full, `push()` never blocks |
| SQLite connection | `dbm_` mutex | used by the writer thread (batches) and by rare synchronous calls (experiments) |
| Live counters (`Stats`, cache hit/miss, current experiment) | `std::atomic` | read by `/api/stats` without locking |
| Open connections, connection threads (`Server`) | `conn_m_` | shutdown waits for `nthreads_ == 0` under this lock |

## Rules
1. **Never hold a lock while doing disk or socket I/O or while sleeping.** (Workers read files and send data outside every lock; the token bucket only waits on its own condition variable.)
2. **At most one lock at a time.** If two are ever needed, take them in this order: scheduler -> cache shard -> token bucket -> metrics queue -> sqlite connection.
3. Always lock with RAII guards (`lock_guard`, `unique_lock`). No manual `lock()/unlock()` except the documented `unlock()` in `TraceThread` before calling the bucket.
4. Only one thread writes to a client socket at a time: the connection thread waits (`future.get()`) while a worker sends the chunk.
5. Shared counters are atomics; shared containers have exactly one named mutex.
6. Shutdown order (`Server::stop`): stop accepting -> shutdown sockets -> wait for connection threads -> stop scheduler -> join workers -> stop trace -> stop DB writer.

## How it is checked
`stress_test`, `test_cache` and `test_server` run under ThreadSanitizer (`-DSANITIZE=thread`) and must report nothing.
During development ThreadSanitizer found one real bug: a connection thread touched the server object after `stop()` returned. It is fixed (see the comment in `Server::accept_loop`).
