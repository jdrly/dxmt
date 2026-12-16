// gw2-test: pure
// gw2-build: clang -c -O1 src/util/sha1/sha1.c -o ${OUT}_sha1.o
// gw2-build: clang++ -std=c++20 -O1 -g -fsanitize=address -Itests/gw2/shim -Itests/gw2 -Isrc/dxmt -Isrc/util -Isrc/winemetal tests/gw2/warm_test.cpp src/dxmt/dxmt_gw2_warm.cpp src/dxmt/dxmt_compile_recipe.cpp src/dxmt/dxmt_gw2_stats.cpp src/dxmt/dxmt_gw2_switches.cpp src/util/sha1/sha1_util.cpp ${OUT}_sha1.o -o $OUT
//
// gw2 (C4, W2/W3): native test of the shared results (src/dxmt/dxmt_compile_results.hpp) with the
// compile service's declared policy, and of the warm plan (src/dxmt/dxmt_gw2_warm.cpp). No Metal.
//
// - Exactly once: live and speculative (warm) jobs racing for overlapping keys on the real service,
//   from several submitting threads, some warm builds failing (abandoned): each key is built
//   successfully once, every job completes, a live job that finds a warm job building its key parks
//   on it and then takes its result.
// - Joins and demand: a live job parked on a running warm job wakes when it publishes; a demand on a
//   live job parked on a queued warm job promotes the warm job past the speculative limits.
// - The plan is bounded: DXMT_WARM_MAX recipes at most, the rest counted as capped; variants once
//   each; other Metal targets and malformed records skipped; recipes deserialize back to their key.
// - The read (#114): a row larger than the buffer grows it, one past the row cap is skipped, a
//   failed batch (SQLITE_BUSY after the retries) stops the read with its code, not silently.
// - Teardown (#88 review): stop() joins the workers while two jobs run, settles every job left (one
//   really parked on a dependency never submitted, queued, waiting, speculative) so their demands
//   return, and the owners can then be freed before the service is destroyed (built with
//   AddressSanitizer: a later touch of a freed job is an error).
// - A ready hit with every worker busy (#88 review): a job whose result is already done is completed at
//   creation, so its demand returns at once; submitted instead, it would wait for a free worker.

#include "dxmt_compile_results.hpp"
#include "dxmt_compile_service.hpp"
#include "dxmt_gw2_warm.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace dxmt;

// the telemetry the service calls (production: dxmt_gw2_compile.cpp)
namespace dxmt::gw2 {
std::atomic<int64_t> g_queue{0}; // #114: the COMPILE queue= gauge (production: dxmt_gw2_compile.cpp)
void compileQueue(int64_t delta) { g_queue += delta; }
void compileThreads(uint64_t) {}
bool compileTiming() { return false; }
int64_t compileNowNs() { return 0; }
std::atomic<uint64_t> g_waits{0};
CompileWaitScope::CompileWaitScope(const compile::JobRecord *) { g_waits++; }
CompileWaitScope::~CompileWaitScope() {}
void compilePromoted() {}
} // namespace dxmt::gw2
extern "C" void NSObject_retain(obj_handle_t) {}
extern "C" void NSObject_release(obj_handle_t) {}

static int failures = 0;
#define CHECK(cond, ...)                                                                                          \
  do {                                                                                                            \
    if (!(cond)) {                                                                                                \
      failures++;                                                                                                 \
      std::printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                                 \
      std::printf(__VA_ARGS__);                                                                                   \
      std::printf("\n");                                                                                          \
    }                                                                                                             \
  } while (0)

// --- jobs over a shared table, as the variant/pipeline jobs and the warm jobs use it

struct Job;
using Table = compile::ResultTable<int, int, Job *>;
using Claim = Table::Claim;

struct Builds {
  std::mutex m;
  std::map<int, int> ok, failed; // per key
};

struct Job {
  int key;
  bool warm;
  bool fails = false; // a warm build that fails (no AIR): abandoned
  Table *table;
  Builds *builds;
  std::vector<Job *> deps;
  std::atomic_bool ready{false};
  std::atomic<int> done_count{0};
  int result = -1;
  bool joined = false;
  compile::JobRecord record;
  // the gate: a job with a gate waits there before it builds (to hold a claim while others arrive)
  std::atomic<bool> *gate = nullptr;
  // a dependency it returns while that isn't done (a run that parks, as a pipeline on its variant)
  Job *park_on = nullptr;

  Job *
  run() {
    if (park_on && !park_on->GetIsDone())
      return park_on;
    int value = 0;
    Job *owner = nullptr;
    switch (table->claim(key, this, &value, &owner)) {
    case Claim::Done:
      result = value;
      return this;
    case Claim::Busy:
      if (warm)
        return this; // a warm job never waits: someone else builds it
      joined = true;
      return owner;
    case Claim::Mine:
      break;
    }
    if (gate)
      while (!gate->load())
        std::this_thread::yield();
    for (volatile int spin = 0; spin < 500; spin = spin + 1)
      ;
    if (fails) {
      std::lock_guard<std::mutex> l(builds->m);
      builds->failed[key]++;
      table->abandon(key, this);
      return this;
    }
    {
      std::lock_guard<std::mutex> l(builds->m);
      builds->ok[key]++;
    }
    result = key * 10;
    table->publish(key, this, result);
    return this;
  }
  bool GetIsDone() { return ready.load(); }
  void SetIsDone(bool v) {
    done_count++;
    ready.store(v);
    ready.notify_all();
  }
};

template <> struct dxmt::compile::JobTraits<Job *> {
  Job *run(Job *job) { return job->run(); }
  bool done(Job *job) { return job->GetIsDone(); }
  void setDone(Job *job) { job->SetIsDone(true); }
  compile::JobRecord &record(Job *job) { return job->record; }
  void deps(Job *job, std::vector<Job *> &out) { out.insert(out.end(), job->deps.begin(), job->deps.end()); }
};

static compile::Options
declared(unsigned workers, unsigned max) {
  compile::Options o;
  o.initial_workers = workers;
  o.max_workers = max;
  o.policy = compile::Policy::Declared;
  return o;
}

static void
exactlyOnce(int round) {
  Table table;
  Builds builds;
  std::vector<std::unique_ptr<Job>> jobs;
  std::mt19937 rng(round);
  constexpr int kKeys = 600, kWarm = 600, kLive = 1800;
  // the warm thread's jobs: every key once, in order; a few fail (no AIR)
  for (int k = 0; k < kWarm; k++) {
    auto j = std::make_unique<Job>();
    j->key = k % kKeys;
    j->warm = true;
    j->fails = rng() % 10 == 0;
    jobs.push_back(std::move(j));
  }
  // live jobs: each key about three times, in random order (variants shared by many pipelines)
  for (int i = 0; i < kLive; i++) {
    auto j = std::make_unique<Job>();
    j->key = int(rng() % kKeys);
    j->warm = false;
    jobs.push_back(std::move(j));
  }
  for (auto &j : jobs) {
    j->table = &table;
    j->builds = &builds;
  }
  {
    compile::Service<Job *> service(declared(2, 0));
    std::thread warm_thread([&] {
      for (int i = 0; i < kWarm; i++)
        service.submit(jobs[i].get(), compile::Lane::Speculative);
    });
    std::vector<std::thread> live;
    for (int t = 0; t < 3; t++)
      live.emplace_back([&, t] {
        for (int i = kWarm + t; i < kWarm + kLive; i += 3)
          service.submit(jobs[i].get());
      });
    warm_thread.join();
    for (auto &t : live)
      t.join();
    // demands on some live jobs while it runs, as the encode thread would
    for (int i = kWarm; i < kWarm + kLive; i += 97)
      compile::demand(jobs[i]->record, jobs[i]->ready);
    for (auto &j : jobs)
      j->ready.wait(false);
  }
  int twice = 0, done_once = 0, wrong = 0, joins = 0, unbuilt = 0;
  for (auto &[k, n] : builds.ok)
    twice += n > 1;
  for (auto &j : jobs) {
    done_once += j->done_count.load() == 1;
    joins += j->joined;
    if (!j->warm && j->result != j->key * 10)
      wrong++;
  }
  for (int k = 0; k < kKeys; k++)
    unbuilt += builds.ok.count(k) == 0 && std::any_of(jobs.begin() + kWarm, jobs.end(), [&](auto &j) { return j->key == k; });
  CHECK(twice == 0, "round %d: %d keys built twice", round, twice);
  CHECK(done_once == int(jobs.size()), "round %d: %d of %zu jobs completed once", round, done_once, jobs.size());
  CHECK(wrong == 0, "round %d: %d live jobs without their key's result", round, wrong);
  CHECK(unbuilt == 0, "round %d: %d keys a live job needed were never built", round, unbuilt);
  size_t failed = 0;
  for (auto &[k, n] : builds.failed)
    failed += n;
  if (round == 0)
    std::printf("     round 0: %zu keys built once each (of %d), %zu warm builds abandoned, %d live joins on a "
                "building owner\n",
                builds.ok.size(), kKeys, failed, joins);
}

// A live job finds a warm job building its key: it parks on it, a demand on it promotes nothing that
// would wait (the owner runs), and it takes the warm result when the warm job publishes.
static void
joinAndDemand() {
  Table table;
  Builds builds;
  std::atomic<bool> open{false};
  Job warm, live;
  warm.key = live.key = 7;
  warm.warm = true;
  live.warm = false;
  warm.gate = &open;
  for (auto *j : {&warm, &live}) {
    j->table = &table;
    j->builds = &builds;
  }
  {
    compile::Service<Job *> service(declared(2, 2));
    service.submit(&warm, compile::Lane::Speculative);
    while (table.size() == 0) // the warm job holds the claim
      std::this_thread::yield();
    service.submit(&live);
    while (!live.joined)
      std::this_thread::yield();
    std::thread demander([&] { compile::demand(live.record, live.ready); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(!live.ready.load(), "the live job waits for the warm owner");
    open = true;
    demander.join();
  }
  CHECK(live.result == 70 && builds.ok[7] == 1, "the live job took the warm result (built %d)", builds.ok[7]);
  std::printf("%s join: a live job parks on the warm owner, takes its result; built once\n",
              live.result == 70 && builds.ok[7] == 1 ? "ok  " : "FAIL");
}

// A live job demanded while 50 warm jobs are queued (one running) doesn't wait for any of them.
static void
demandNotDelayed() {
  Table table;
  Builds builds;
  std::atomic<bool> open{false};
  std::vector<std::unique_ptr<Job>> warm;
  for (int i = 0; i < 50; i++) {
    auto j = std::make_unique<Job>();
    j->key = 100 + i;
    j->warm = true;
    j->table = &table;
    j->builds = &builds;
    warm.push_back(std::move(j));
  }
  warm[0]->gate = &open; // the one running speculative job, held
  Job live;
  live.key = 1;
  live.warm = false;
  live.table = &table;
  live.builds = &builds;
  {
    compile::Service<Job *> service(declared(2, 2));
    for (auto &j : warm)
      service.submit(j.get(), compile::Lane::Speculative);
    while (table.size() == 0)
      std::this_thread::yield();
    auto t0 = std::chrono::steady_clock::now();
    service.submit(&live);
    compile::demand(live.record, live.ready);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    size_t warm_done = 0;
    for (auto &j : warm)
      warm_done += j->GetIsDone();
    CHECK(live.result == 10 && warm_done == 0, "the demanded live job ran first (%zu warm jobs done)", warm_done);
    std::printf("%s demand: a live job submitted behind 50 warm jobs (one running) completes in %.2f ms, none "
                "of the queued warm jobs before it\n",
                live.result == 10 && warm_done == 0 ? "ok  " : "FAIL", ms);
    open = true;
    for (auto &j : warm)
      j->ready.wait(false);
  }
}

// --- the plan

static std::vector<uint8_t>
recordedRecipe(uint32_t target, int vs, int ps, WMTPixelFormat depth = WMTPixelFormatInvalid,
               WMTPixelFormat stencil = WMTPixelFormatInvalid) {
  compile::PipelineRecipe r;
  WMTRenderPipelineInfo info{};
  WMT::InitializeRenderPipelineInfo(info);
  info.colors[0].pixel_format = WMTPixelFormat(70 + vs % 3);
  info.depth_pixel_format = depth;
  info.stencil_pixel_format = stencil;
  r = compile::recipeFromInfo(info);
  r.metal_version = target;
  uint32_t a = vs, b = vs + 1000, c = ps, d = ps + 2000;
  r.vs = compile::VariantKey{Sha1HashState::compute(&a, 4), Sha1HashState::compute(&b, 4)};
  if (ps >= 0)
    r.ps = compile::VariantKey{Sha1HashState::compute(&c, 4), Sha1HashState::compute(&d, 4)};
  gw2::RecipeBytes bytes;
  compile::serialize(r, bytes);
  // deserialize gives the same recipe back (its key)
  compile::PipelineRecipe back;
  if (!compile::deserialize(bytes.data.data(), bytes.data.size(), back) ||
      compile::recipeKey(back) != compile::recipeKey(r))
    failures++, std::printf("FAIL: a recipe didn't deserialize to itself\n");
  return bytes.data;
}

static void
plan() {
  gw2::WarmPlan p;
  int n = 0;
  // 5,000 recipes over 300 vertex and 500 pixel variants; every tenth for another target
  for (int i = 0; i < 5000; i++, n++) {
    auto rec = recordedRecipe(i % 10 == 0 ? 310 : 320, i % 300, i % 7 == 0 ? -1 : i % 500);
    gw2::warmPlanAdd(p, rec.data(), rec.size(), 320, gw2::WarmMode::All, 2048);
  }
  uint8_t junk[7] = {1, 0, 0, 0, 9, 9, 9};
  gw2::warmPlanAdd(p, junk, sizeof(junk), 320, gw2::WarmMode::All, 2048);
  auto short_rec = recordedRecipe(320, 1, 1);
  gw2::warmPlanAdd(p, short_rec.data(), short_rec.size() - 1, 320, gw2::WarmMode::All, 2048);
  bool bounded = p.recipes == 2048 && p.pipelines.size() == 2048 && p.variants.size() <= 2 * 2048;
  CHECK(bounded, "plan bounded: %llu recipes, %zu pipelines, %zu variants", (unsigned long long)p.recipes,
        p.pipelines.size(), p.variants.size());
  CHECK(p.other_target > 0 && p.malformed == 2, "skipped: other target %llu, malformed %llu",
        (unsigned long long)p.other_target, (unsigned long long)p.malformed);
  CHECK(p.recipes + p.capped + p.other_target + p.malformed == uint64_t(n) + 2, "every record accounted for");
  std::set<std::string> names;
  for (auto &v : p.variants)
    names.insert(gw2::warmFunctionName(v));
  CHECK(names.size() == p.variants.size(), "variants once each");
  bool vs_name = gw2::warmFunctionName(p.variants[0]).rfind("vs_", 0) == 0 &&
                 gw2::warmFunctionName(p.variants[0]).size() == 3 + 8 + 1 + 40;
  CHECK(vs_name, "function names as CreateVariantShader's: %s", gw2::warmFunctionName(p.variants[0]).c_str());
  gw2::WarmPlan f;
  for (int i = 0; i < 100; i++) {
    auto rec = recordedRecipe(320, i % 30, i % 40);
    gw2::warmPlanAdd(f, rec.data(), rec.size(), 320, gw2::WarmMode::Functions, 2048);
  }
  CHECK(f.pipelines.empty() && f.variants.size() == 30 + 40, "functions only: %zu variants, %zu pipelines",
        f.variants.size(), f.pipelines.size());
  std::printf("%s plan: %llu of %d recipes planned (cap 2048), %llu capped, %llu other target, %llu malformed; %zu "
              "variants once each\n",
              bounded ? "ok  " : "FAIL", (unsigned long long)p.recipes, n, (unsigned long long)p.capped,
              (unsigned long long)p.other_target, (unsigned long long)p.malformed, p.variants.size());
}

// #88 review, Blocker: stop() before the job owners go.
static void
teardown(compile::Policy policy) {
  Table table;
  Builds builds;
  std::atomic<bool> open{false};
  std::vector<std::unique_ptr<Job>> jobs;
  auto job = [&](int key, bool warm) {
    auto j = std::make_unique<Job>();
    j->key = key;
    j->warm = warm;
    j->table = &table;
    j->builds = &builds;
    jobs.push_back(std::move(j));
    return jobs.back().get();
  };
  Job *running = job(1, false), *waiting = job(2, false), *queued = job(3, false), *spec = job(4, true);
  Job *never = job(5, false);   // a dependency never submitted
  Job *parked = job(6, false);  // runs and parks on it (#88 review: a real park)
  Job *blocker = job(7, false); // then holds the second worker, so the rest stays queued
  running->gate = blocker->gate = &open;
  waiting->deps.push_back(running);
  parked->park_on = never;
  compile::Options o;
  o.initial_workers = 2;
  o.max_workers = 2;
  o.policy = policy;
  int64_t queue_before = gw2::g_queue.load();
  auto service = std::make_unique<compile::Service<Job *>>(o);
  service->submit(running);
  while (table.size() < 1) // worker 1 holds `running` at the gate
    std::this_thread::yield();
  service->submit(parked);
  while (parked->record.state.load() != compile::JobState::Parked) // worker 2 ran it: parked on `never`
    std::this_thread::yield();
  service->submit(blocker);
  while (table.size() < 2) // worker 2 holds `blocker` at the gate
    std::this_thread::yield();
  if (policy == compile::Policy::Declared) {
    service->submit(waiting);
    service->submit(spec, compile::Lane::Speculative);
  }
  service->submit(queued);
  std::thread demander([&] { compile::demand(queued->record, queued->ready); });
  std::thread parked_demander([&] { compile::demand(parked->record, parked->ready); });
  std::thread opener([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    open = true; // both held jobs finish their runs while stop() waits for them
  });
  bool parked_before = parked->record.state.load() == compile::JobState::Parked && !parked->GetIsDone();
  int64_t queue_held = gw2::g_queue.load() - queue_before;
  service->stop();
  opener.join();
  int64_t queue_after = gw2::g_queue.load() - queue_before;
  // settled: both demands return (a regression would leave one waiting forever: fail, don't hang)
  for (int i = 0; i < 500 && !(queued->GetIsDone() && parked->GetIsDone()); i++)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  if (!(queued->GetIsDone() && parked->GetIsDone())) {
    std::printf("FAIL teardown (%s): a demand still waits 5 s after stop (queued %d, parked %d)\n1 FAILED\n",
                policy == compile::Policy::Legacy ? "legacy" : "declared", queued->GetIsDone(), parked->GetIsDone());
    std::fflush(stdout);
    _exit(1);
  }
  demander.join();
  parked_demander.join();
  bool settled = running->GetIsDone() && blocker->GetIsDone() && queued->GetIsDone() && parked->GetIsDone() &&
                 parked->done_count.load() == 1 && !never->GetIsDone() &&
                 (policy == compile::Policy::Legacy || (waiting->GetIsDone() && spec->GetIsDone()));
  CHECK(parked_before, "teardown (%s): a job was really parked before stop",
        policy == compile::Policy::Legacy ? "legacy" : "declared");
  CHECK(settled, "teardown (%s): every job done after stop, the parked one once",
        policy == compile::Policy::Legacy ? "legacy" : "declared");
  // #114: the queue= gauge counts the jobs stop() settled out too (submitted, never run by a worker)
  bool gauge = queue_held >= 3 && queue_after == 0;
  CHECK(gauge, "teardown (%s): queue= %lld before stop, %lld after (want 0)",
        policy == compile::Policy::Legacy ? "legacy" : "declared", (long long)queue_held, (long long)queue_after);
  jobs.clear();    // the owners go (the pipeline cache's maps) ...
  service.reset(); // ... before the service: nothing may touch them now (ASan)
  std::printf("%s teardown (%s): stop joins two workers mid-run, settles a parked, a queued%s job; their "
              "demands return; queue= back to 0 (%lld before); owners freed before the service\n",
              settled && parked_before && gauge ? "ok  " : "FAIL",
              policy == compile::Policy::Legacy ? "legacy" : "declared",
              policy == compile::Policy::Legacy ? "" : ", a waiting and a speculative", (long long)queue_held);
}

// #88 review, High: a done result is taken when the job is created, so a demand needs no worker.
static void
readyHitSaturated() {
  Table table;
  Builds builds;
  std::atomic<bool> open{false};
  std::vector<std::unique_ptr<Job>> busy;
  compile::Service<Job *> service(declared(2, 2));
  for (int i = 0; i < 2; i++) {
    auto j = std::make_unique<Job>();
    j->key = 100 + i;
    j->warm = false;
    j->table = &table;
    j->builds = &builds;
    j->gate = &open;
    service.submit(j.get());
    busy.push_back(std::move(j));
  }
  while (table.size() < 2) // both workers hold a claim and wait at the gate
    std::this_thread::yield();
  // key 7 is done (warmed earlier)
  Job warm;
  warm.key = 7;
  int dummy;
  Job *owner;
  table.claim(7, &warm, &dummy, &owner);
  table.publish(7, &warm, 70);
  // as get_shader / GetGraphicsPipeline do: done -> complete it now, don't submit
  Job hit;
  hit.key = 7;
  int value = 0;
  auto waits_before = gw2::g_waits.load();
  bool taken = table.find(7, &value, &owner) == Claim::Done;
  if (taken) {
    hit.result = value;
    compile::completedWithoutRun(hit.record);
    hit.SetIsDone(true);
  }
  auto t0 = std::chrono::steady_clock::now();
  compile::demand(hit.record, hit.ready);
  double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  // the same job submitted instead: it waits for a worker (both busy)
  Job submitted;
  submitted.key = 7;
  submitted.warm = false;
  submitted.table = &table;
  submitted.builds = &builds;
  service.submit(&submitted);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  bool would_wait = !submitted.GetIsDone();
  bool ok = taken && hit.result == 70 && gw2::g_waits.load() == waits_before && would_wait;
  CHECK(ok, "ready hit: taken=%d result=%d waits=%llu would_wait=%d", taken, hit.result,
        (unsigned long long)(gw2::g_waits.load() - waits_before), would_wait);
  std::printf("%s ready hit with both workers busy: completed at creation, its demand returned in %.3f ms with "
              "no wait (submitted, it still waited for a worker after 30 ms)\n",
              ok ? "ok  " : "FAIL", ms);
  open = true;
  submitted.ready.wait(false);
}

// #114: the warm thread's read (warmRead) against a fake bridge call 193 with cache.c's semantics:
// a row larger than the buffer grows it, one larger than the row cap is skipped (the rows after it
// still planned), and a failed batch (status 2, SQLITE_BUSY after the bridge's retries) stops the
// read with its code instead of passing for the end of the data.
struct FakeRow {
  uint64_t rowid;
  std::vector<uint8_t> value; // the recipe
  uint64_t size = 0;          // with an empty value: the row's size without storing it (a huge row)
};

static gw2::WarmBatch
fakeEnumerate(const std::vector<FakeRow> &rows, uint64_t after, uint8_t *buffer, uint64_t capacity,
              uint64_t fail_after_rowid, uint32_t busy) {
  gw2::WarmBatch b;
  b.last_rowid = after;
  b.busy = busy;
  for (auto &r : rows) {
    if (r.rowid <= after)
      continue;
    if (r.rowid > fail_after_rowid) {
      b.status = 2;
      b.error = 5; // SQLITE_BUSY
      return b;
    }
    uint64_t need = 8 + 21 + (r.value.empty() ? r.size : r.value.size());
    if (b.used + need > capacity) {
      b.more = true;
      b.need = need;
      b.need_rowid = r.rowid;
      return b;
    }
    uint32_t kl = 21, vl = uint32_t(r.value.size());
    std::memcpy(buffer + b.used, &kl, 4);
    std::memset(buffer + b.used + 4, 'R', kl);
    std::memcpy(buffer + b.used + 4 + kl, &vl, 4);
    std::memcpy(buffer + b.used + 8 + kl, r.value.data(), vl);
    b.used += need;
    b.count++;
    b.last_rowid = r.rowid;
  }
  return b;
}

static void
warmReadErrors() {
  std::vector<FakeRow> rows;
  uint64_t rowid = 0;
  auto recipe = [&](int i) { rows.push_back({++rowid, recordedRecipe(320, i, i)}); };
  for (int i = 0; i < 10; i++)
    recipe(i);
  // a 2 MiB row: grows the 1 MiB buffer (a malformed record once read: the plan counts it)
  rows.push_back({++rowid, std::vector<uint8_t>(2 << 20, 0xab)});
  for (int i = 10; i < 20; i++)
    recipe(i);
  // a 40 MiB row, over the 16 MiB cap: skipped
  rows.push_back({++rowid, {}, 40ull << 20});
  for (int i = 20; i < 30; i++)
    recipe(i);
  std::atomic<bool> stop{false};
  uint64_t calls = 0;
  gw2::WarmPlan p;
  gw2::warmRead(
      p,
      [&](uint64_t after, uint8_t *buffer, uint64_t capacity) {
        calls++;
        return fakeEnumerate(rows, after, buffer, capacity, ~0ull, 0);
      },
      320, gw2::WarmMode::All, 2048, stop
  );
  bool grown = p.recipes == 30 && p.malformed == 1 && p.oversized == 1 && p.read_error == 0 &&
               p.buffer_bytes == 8 + 21 + (2u << 20) && calls < 10;
  CHECK(grown, "read: %llu recipes, %llu malformed, %llu oversized, error %u, buffer %llu B, %llu calls",
        (unsigned long long)p.recipes, (unsigned long long)p.malformed, (unsigned long long)p.oversized,
        p.read_error, (unsigned long long)p.buffer_bytes, (unsigned long long)calls);

  // BUSY past the bridge's retries after row 15: the rows before it are planned, the error is kept
  gw2::WarmPlan q;
  gw2::warmRead(
      q, [&](uint64_t after, uint8_t *buffer, uint64_t capacity) {
        return fakeEnumerate(rows, after, buffer, capacity, 15, 50);
      },
      320, gw2::WarmMode::All, 2048, stop
  );
  bool busy = q.read_error == 5 && q.busy >= 50 && q.recipes == 14 && q.malformed == 1;
  CHECK(busy, "busy: error %u, %llu retries, %llu recipes before it", q.read_error, (unsigned long long)q.busy,
        (unsigned long long)q.recipes);

  // an answer that can't be stepped past (0 rows, more, but no larger row) ends the read, reported
  gw2::WarmPlan r;
  uint64_t stuck_calls = 0;
  gw2::warmRead(
      r,
      [&](uint64_t after, uint8_t *, uint64_t) {
        stuck_calls++;
        gw2::WarmBatch b;
        b.last_rowid = after;
        b.more = true;
        return b;
      },
      320, gw2::WarmMode::All, 2048, stop
  );
  bool stuck = r.read_error != 0 && stuck_calls == 1;
  CHECK(stuck, "stuck: error %u after %llu calls", r.read_error, (unsigned long long)stuck_calls);
  std::printf("%s warm read (#114): a 2 MiB row grows the buffer, a 40 MiB one is skipped (%llu recipes planned); "
              "BUSY stops it with error %u after %llu recipes; a stuck answer ends it\n",
              grown && busy && stuck ? "ok  " : "FAIL", (unsigned long long)p.recipes, q.read_error,
              (unsigned long long)q.recipes);
}

// The cap's count: with batches of a few rows (the UAT's 3,672 recipes came in two 1 MiB batches), every
// recipe over DXMT_WARM_MAX is counted as capped, not only the rest of the batch that reached the cap.
static void
warmReadCapped() {
  std::vector<FakeRow> rows;
  uint64_t rowid = 0;
  for (int i = 0; i < 50; i++)
    rows.push_back({++rowid, recordedRecipe(320, i, i)});
  uint64_t row = 8 + 21 + rows[0].value.size();
  std::atomic<bool> stop{false};
  uint64_t calls = 0;
  gw2::WarmPlan p;
  gw2::warmRead(
      p,
      [&](uint64_t after, uint8_t *buffer, uint64_t capacity) {
        calls++;
        return fakeEnumerate(rows, after, buffer, std::min<uint64_t>(capacity, 4 * row), ~0ull, 0); // 4 rows
      },
      320, gw2::WarmMode::All, 10, stop
  );
  bool counted = p.recipes == 10 && p.pipelines.size() == 10 && p.capped == 40 && p.read_error == 0 && calls >= 13;
  CHECK(counted, "capped: %llu planned, %llu capped of 50, %llu calls", (unsigned long long)p.recipes,
        (unsigned long long)p.capped, (unsigned long long)calls);
  std::printf("%s warm read: cap 10 of 50 recipes in batches of 4: %llu planned, %llu capped (every one over the "
              "cap)\n",
              counted ? "ok  " : "FAIL", (unsigned long long)p.recipes, (unsigned long long)p.capped);
}

// gw2 (#418): default DXMT_WARM_MAX headroom, no-stencil skip when off, and synthesis + deduplication when on.
static void
warmNoStencil() {
  CHECK(gw2::warmMax() == 16384, "default warmMax=%u (want 16384)", gw2::warmMax());
  auto d32s8_0 = recordedRecipe(320, 1, 2, WMTPixelFormatDepth32Float_Stencil8, WMTPixelFormatDepth32Float_Stencil8);
  auto d32s8_0_ns = recordedRecipe(320, 1, 2, WMTPixelFormatDepth32Float_Stencil8, WMTPixelFormatInvalid);
  auto d32s8_1 = recordedRecipe(320, 3, 4, WMTPixelFormatDepth32Float_Stencil8, WMTPixelFormatDepth32Float_Stencil8);
  auto d32 = recordedRecipe(320, 5, 6, WMTPixelFormatDepth32Float, WMTPixelFormatInvalid);
  auto color = recordedRecipe(320, 7, 8);

  // Off: no synthesized variants, and recorded no-stencil recipes are skipped in both warmPlanAdd and warmRead.
  gw2::WarmPlan off;
  gw2::warmPlanAdd(off, d32s8_0.data(), d32s8_0.size(), 320, gw2::WarmMode::All, 100, false);
  gw2::warmPlanAdd(off, d32s8_0_ns.data(), d32s8_0_ns.size(), 320, gw2::WarmMode::All, 100, false);
  gw2::warmPlanAdd(off, d32.data(), d32.size(), 320, gw2::WarmMode::All, 100, false);
  gw2::warmPlanAdd(off, color.data(), color.size(), 320, gw2::WarmMode::All, 100, false);
  CHECK(off.recipes == 3 && off.pipelines.size() == 3,
        "warm_no_stencil=false (warmPlanAdd): recipes=%llu pipelines=%zu",
        (unsigned long long)off.recipes, off.pipelines.size());

  std::vector<FakeRow> rows = {
      {1, d32s8_0},
      {2, d32s8_0_ns},
      {3, d32},
  };
  gw2::WarmUseTable use_tbl;
  std::atomic<bool> stop{false};
  gw2::WarmPlan off_read;
  gw2::warmRead(
      off_read,
      [&](uint64_t after, uint8_t *buffer, uint64_t capacity) {
        return fakeEnumerate(rows, after, buffer, capacity, ~0ull, 0);
      },
      320, gw2::WarmMode::All, 100, stop, 100, &use_tbl, false
  );
  CHECK(off_read.recipes == 2 && off_read.pipelines.size() == 2,
        "warm_no_stencil=false (warmRead): recipes=%llu pipelines=%zu",
        (unsigned long long)off_read.recipes, off_read.pipelines.size());

  // On: Depth32Float_Stencil8 adds stencil=Invalid sharing {vs, ps}; existing no-stencil recipe deduplicates in both orders.
  gw2::WarmPlan on;
  gw2::warmPlanAdd(on, d32s8_0.data(), d32s8_0.size(), 320, gw2::WarmMode::All, 100, true);
  gw2::warmPlanAdd(on, d32s8_0_ns.data(), d32s8_0_ns.size(), 320, gw2::WarmMode::All, 100, true);
  gw2::warmPlanAdd(on, d32.data(), d32.size(), 320, gw2::WarmMode::All, 100, true);
  gw2::warmPlanAdd(on, color.data(), color.size(), 320, gw2::WarmMode::All, 100, true);
  CHECK(on.recipes == 4 && on.pipelines.size() == 4 && on.variants.size() == 6,
        "warm_no_stencil=true (base first): recipes=%llu pipelines=%zu variants=%zu",
        (unsigned long long)on.recipes, on.pipelines.size(), on.variants.size());
  CHECK(on.pipelines[0].stencil_pixel_format == WMTPixelFormatDepth32Float_Stencil8 &&
            on.pipelines[1].stencil_pixel_format == WMTPixelFormatInvalid &&
            on.pipeline_variants[0] == on.pipeline_variants[1],
        "synthesized no-stencil variant shares vs/ps indices");

  // Reverse order: recorded no-stencil before base also deduplicates cleanly.
  gw2::WarmPlan rev;
  gw2::warmPlanAdd(rev, d32s8_0_ns.data(), d32s8_0_ns.size(), 320, gw2::WarmMode::All, 100, true);
  gw2::warmPlanAdd(rev, d32s8_0.data(), d32s8_0.size(), 320, gw2::WarmMode::All, 100, true);
  gw2::warmPlanAdd(rev, d32s8_1.data(), d32s8_1.size(), 320, gw2::WarmMode::All, 100, true);
  CHECK(rev.recipes == 3 && rev.pipelines.size() == 4 && rev.variants.size() == 4,
        "warm_no_stencil=true (no-stencil first): recipes=%llu pipelines=%zu variants=%zu",
        (unsigned long long)rev.recipes, rev.pipelines.size(), rev.variants.size());
  std::printf("%s warm no-stencil (#418): warmMax=%u, Depth32Float_Stencil8 skips when off, synthesizes stencil=Invalid and deduplicates when on\n",
              failures ? "FAIL" : "ok  ", gw2::warmMax());
}

// gw2 (#297): a row whose lengths overrun what its batch used (or the buffer) is not handed on, and the
// read ends with read_error. Each case is one batch with more = false, so a missing check can't loop.
// The key overrun comes last: without the check it reads 2 GiB past the 1 MiB buffer (AddressSanitizer).
static void
warmReadRowBounds() {
  auto put = [](uint8_t *at, uint32_t v) { std::memcpy(at, &v, 4); };
  struct Result {
    uint64_t rows;
    uint32_t error;
  };
  auto read = [&](const std::function<void(uint8_t *, uint64_t, gw2::WarmBatch &)> &fill) {
    std::atomic<bool> stop{false};
    Result r{0, 0};
    r.error = gw2::warmReadRows(
        [&](uint64_t, uint8_t *buffer, uint64_t capacity) {
          gw2::WarmBatch b;
          fill(buffer, capacity, b);
          return b;
        },
        stop, [&](const uint8_t *, uint32_t, const uint8_t *, uint32_t) { r.rows++; }
    );
    return r;
  };
  // a good row: key "abcd", value 6 bytes
  auto good = [&](uint8_t *at) {
    put(at, 4);
    std::memcpy(at + 4, "abcd", 4);
    put(at + 8, 6);
    std::memset(at + 12, 'v', 6);
    return uint64_t(18);
  };
  Result one = read([&](uint8_t *buffer, uint64_t, gw2::WarmBatch &b) {
    b.used = good(buffer);
    b.count = 1;
  });
  CHECK(one.rows == 1 && one.error == 0, "good row: %llu rows, error %u", (unsigned long long)one.rows, one.error);
  // the value overruns: 4-byte key, value length 1000, 8 bytes of it in the batch
  auto value_overrun = [&](uint8_t *at) {
    put(at, 4);
    std::memcpy(at + 4, "abcd", 4);
    put(at + 8, 1000);
    return uint64_t(20);
  };
  Result value = read([&](uint8_t *buffer, uint64_t, gw2::WarmBatch &b) {
    b.used = value_overrun(buffer);
    b.count = 1;
  });
  CHECK(value.rows == 0 && value.error != 0, "value overrun: %llu rows, error %u", (unsigned long long)value.rows,
        value.error);
  // a good row, then a bad one in the same batch: the good one is handed on, the read ends
  Result after = read([&](uint8_t *buffer, uint64_t, gw2::WarmBatch &b) {
    uint64_t p = good(buffer);
    b.used = p + value_overrun(buffer + p);
    b.count = 2;
  });
  CHECK(after.rows == 1 && after.error != 0, "good then truncated: %llu rows, error %u",
        (unsigned long long)after.rows, after.error);
  // the batch says it used 100 bytes more than the buffer has; its row's value would cross the end
  Result past = read([&](uint8_t *buffer, uint64_t capacity, gw2::WarmBatch &b) {
    uint32_t kl = uint32_t(capacity - 16);
    put(buffer, kl);
    put(buffer + 4 + kl, 50);
    b.used = capacity + 100;
    b.count = 1;
  });
  CHECK(past.rows == 0 && past.error != 0, "used past the buffer: %llu rows, error %u", (unsigned long long)past.rows,
        past.error);
  // the key overruns: key length 0x7fffffff in a 16-byte batch
  Result key = read([&](uint8_t *buffer, uint64_t, gw2::WarmBatch &b) {
    put(buffer, 0x7fffffff);
    b.used = 16;
    b.count = 1;
  });
  CHECK(key.rows == 0 && key.error != 0, "key overrun: %llu rows, error %u", (unsigned long long)key.rows, key.error);
  bool ok = one.rows == 1 && !one.error && !value.rows && value.error && after.rows == 1 && after.error &&
            !past.rows && past.error && !key.rows && key.error;
  std::printf("%s warm read (#297): a row overrunning its batch (key, value, after a good row, past the buffer) "
              "ends the read with an error, none of it handed on\n",
              ok ? "ok  " : "FAIL");
}

int
main() {
  for (int round = 0; round < 10; round++)
    exactlyOnce(round);
  std::printf("%s exactly once: 10 rounds of 600 warm + 1,800 live jobs over 600 keys, 4 submitting threads\n",
              failures ? "FAIL" : "ok  ");
  joinAndDemand();
  demandNotDelayed();
  plan();
  warmNoStencil();
  warmReadErrors();
  warmReadCapped();
  warmReadRowBounds();
  teardown(compile::Policy::Declared);
  teardown(compile::Policy::Legacy);
  readyHitSaturated();
  std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
