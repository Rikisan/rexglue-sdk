/**
 * @file        graphics/native_submission_jobs_test.cpp
 * @brief       Tests for the native renderer's pool of free submission jobs
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/native/submission_jobs.h>

using rex::graphics::native::KeepsStreamAllocations;
using rex::graphics::native::RecycleSubmissionJob;
using rex::graphics::native::TakeSubmissionJob;

namespace {

// Submitter::Job's parts the pool looks at.
struct FakeJob {
  struct {
    std::vector<uintmax_t> main, hoisted;
  } streams;
  std::function<void()> callback;
};

// Submitter's frame as the threaded path runs it, one step at a time: Submit
// takes a free job and swaps the recorder's streams into it
// (CommandRecorder::TakeStreams), the present queues a callback-only job
// (QueueAfterSubmissions), and the thread runs both and recycles them.
struct FrameModel {
  std::vector<uintmax_t> recorder_main, recorder_hoisted;
  std::deque<FakeJob> queue;
  std::vector<FakeJob> free_jobs;
  uint64_t recorder_growths = 0;
  uint64_t callbacks_run = 0;

  void Record(size_t main_words, size_t hoisted_words) {
    if (recorder_main.capacity() < main_words || recorder_hoisted.capacity() < hoisted_words) {
      ++recorder_growths;
    }
    recorder_main.resize(main_words, 1);
    recorder_hoisted.resize(hoisted_words, 2);
  }
  void Submit() {
    FakeJob job = TakeSubmissionJob(free_jobs);
    recorder_main.swap(job.streams.main);
    recorder_hoisted.swap(job.streams.hoisted);
    recorder_main.clear();
    recorder_hoisted.clear();
    queue.push_back(std::move(job));
  }
  void QueueAfterSubmissions() {
    FakeJob job;
    job.callback = [this] { ++callbacks_run; };
    queue.push_back(std::move(job));
  }
  // Submitter::SubmissionThread for everything queued.
  void RunThread() {
    while (!queue.empty()) {
      FakeJob job = std::move(queue.front());
      queue.pop_front();
      if (job.callback) {
        job.callback();
        job.callback = nullptr;
        RecycleSubmissionJob(free_jobs, std::move(job));
        continue;
      }
      job.streams.main.clear();
      job.streams.hoisted.clear();
      RecycleSubmissionJob(free_jobs, std::move(job));
    }
  }
};

}  // namespace

TEST_CASE("Only a job with stream allocations keeps them for reuse", "[graphics][native]") {
  FakeJob fresh;
  CHECK_FALSE(KeepsStreamAllocations(fresh));
  FakeJob streams;
  streams.streams.main.reserve(16);
  CHECK(KeepsStreamAllocations(streams));
  FakeJob hoisted_only;
  hoisted_only.streams.hoisted.reserve(16);
  CHECK(KeepsStreamAllocations(hoisted_only));
  // Cleared streams keep their capacity: still worth pooling.
  streams.streams.main.assign(16, 0);
  streams.streams.main.clear();
  CHECK(KeepsStreamAllocations(streams));
}

TEST_CASE("A callback-only job is dropped, not pooled", "[graphics][native]") {
  std::vector<FakeJob> free_jobs;
  FakeJob callback_job;
  callback_job.callback = [] {};
  callback_job.callback = nullptr;
  RecycleSubmissionJob(free_jobs, std::move(callback_job));
  CHECK(free_jobs.empty());

  FakeJob stream_job;
  stream_job.streams.main.reserve(64);
  RecycleSubmissionJob(free_jobs, std::move(stream_job));
  REQUIRE(free_jobs.size() == 1);
  CHECK(free_jobs.back().streams.main.capacity() >= 64);
}

TEST_CASE("Taking a job gives the newest pooled one, else a new one", "[graphics][native]") {
  std::vector<FakeJob> free_jobs;
  CHECK(TakeSubmissionJob(free_jobs).streams.main.capacity() == 0);
  FakeJob older, newer;
  older.streams.main.reserve(8);
  newer.streams.main.reserve(128);
  RecycleSubmissionJob(free_jobs, std::move(older));
  RecycleSubmissionJob(free_jobs, std::move(newer));
  CHECK(TakeSubmissionJob(free_jobs).streams.main.capacity() >= 128);
  CHECK(TakeSubmissionJob(free_jobs).streams.main.capacity() >= 8);
  CHECK(free_jobs.empty());
}

TEST_CASE("Presented frames keep the pool and the recorder's streams bounded",
          "[graphics][native]") {
  FrameModel model;
  for (int frame = 0; frame < 6000; ++frame) {
    model.Record(16 * 1024, 1024);
    model.Submit();
    model.QueueAfterSubmissions();
    model.RunThread();
    // One stream job in flight: one free job after the thread ran it.
    REQUIRE(model.free_jobs.size() == 1);
  }
  CHECK(model.callbacks_run == 6000);
  // The first two frames grow the two sets of streams that then take turns
  // between the recorder and the pooled job; later frames reuse them.
  CHECK(model.recorder_growths == 2);
}

TEST_CASE("Two frames in flight keep two pooled jobs", "[graphics][native]") {
  FrameModel model;
  for (int frame = 0; frame < 1000; ++frame) {
    model.Record(4096, 256);
    model.Submit();
    model.QueueAfterSubmissions();
    model.Record(4096, 256);
    model.Submit();
    model.QueueAfterSubmissions();
    model.RunThread();
    REQUIRE(model.free_jobs.size() <= 2);
  }
  CHECK(model.callbacks_run == 2000);
  CHECK(model.recorder_growths <= 3);
}
