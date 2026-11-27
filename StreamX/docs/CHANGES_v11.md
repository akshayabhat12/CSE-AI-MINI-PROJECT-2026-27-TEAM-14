# Changes in v11 (on top of v10)

1. **Scheduler (server/scheduler.hpp)** - Gold never waits longer than Silver any more when most clients are Gold.
   Silver's reserved share (gold_streak) and its aged pick now require that the oldest Silver request arrived no later than the
   oldest Gold request. Silver is still never starved (it is served once it is the oldest request). With few Gold clients nothing changes.
   Measured with 9 Gold + 3 Silver clients, 2 workers, 2500 kbps: Gold 6.5 s vs Silver 4.6 s (wrong) -> Gold 5.9 s vs Silver 6.3 s.
   3 new tests in tests/test_scheduler.cpp (they fail on v10).
2. **Stored experiments (server/db.cpp)** - Gold/Silver wait is averaged only while both classes are still active, so the end of a run
   (one class finished, queue draining) no longer distorts the comparison. New index idx_req_exp_tier. 1 new test in tests/test_db.cpp.
3. **Server dashboard (web/js/admin.js, admin.html, css/theme.css)**
   - Charts froze after a server restart (uptime went backwards and every new point was ignored): now the history resets.
   - Stored experiments: Gold/Silver wait columns moved to the front (they were hidden behind a horizontal scroll); a row is
     marked red when Gold waited clearly longer than Silver; column alignment fixed.
   - Users table uses the same table style as the others.

# Changes in v12 (on top of v11)

4. **tests/test_peer.cpp** - `owner_down_falls_back_to_local_disk_and_breaker_opens` failed about 1 run in 3 (also on v10). The test picks random
   ports, the ring depends on the port numbers, and with only 30 chunks the dead pod owned fewer than the 8 chunks the test needs in ~17 % of runs.
   Now 120 chunks: 0 failures in 40 runs. (A test problem, not a server problem.)
5. **Phone navigation (web/css/theme.css, web/js/common.js)** - at 360-390 px the nav bar was clipped and the current page's tab was hidden off
   the right edge. Tabs are tighter on small screens and the bar scrolls so the current tab is always visible.
6. **Sign out on every page (web/js/common.js)** - only the Overview page had a Sign out link; now Client, Server and Watch pages have it too (shown only when logged in).
