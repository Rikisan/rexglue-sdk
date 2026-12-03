/**
 * @file        graphics/native/submission_jobs.h
 * @brief       Native renderer: the submission thread's pool of free jobs
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <utility>
#include <vector>

namespace rex::graphics::native {

// The free jobs of Submitter's thread. A job that carried a frame's command
// streams comes back here so the next Submit reuses the streams' allocations
// (swapped into the recorder), the newest first.
//
// A callback-only job (QueueAfterSubmissions, one per presented frame with
// native_threaded_submission) is made fresh and never carries streams. Pooling
// it added a job to the pool every frame, and the next Submit, taking the
// newest, got its empty streams: the recorder grew its streams again every
// frame while the warmed ones sank under the empty jobs.
template <typename Job>
bool KeepsStreamAllocations(const Job& job) {
  return job.streams.main.capacity() != 0 || job.streams.hoisted.capacity() != 0;
}

// Pools `job` when it has stream allocations to reuse; drops it otherwise.
template <typename Job>
void RecycleSubmissionJob(std::vector<Job>& free_jobs, Job&& job) {
  if (!KeepsStreamAllocations(job)) {
    return;
  }
  free_jobs.push_back(std::move(job));
}

// The newest free job, or a new one.
template <typename Job>
Job TakeSubmissionJob(std::vector<Job>& free_jobs) {
  if (free_jobs.empty()) {
    return Job{};
  }
  Job job = std::move(free_jobs.back());
  free_jobs.pop_back();
  return job;
}

}  // namespace rex::graphics::native
