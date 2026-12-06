// C3' JobModel over the facade's stub engine ("hu_postflop_stub": simulated 8 ms iterations), and the
// command half of contract C8 against tests/fixtures/jobstate/transitions.json.
#include <nlohmann/json.hpp>

#include "app/job_model.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

TEST(app_job_commands_match_c8_fixture) {
  const auto doc =
      nlohmann::json::parse(test::read_text(test::source_path("tests/fixtures/jobstate/transitions.json")));
  const auto& states = doc.at("states");
  CHECK_EQ(states.size(), size_t(9));
  const JobCommand cmds[] = {JobCommand::kBuild,          JobCommand::kGo,   JobCommand::kStop,
                             JobCommand::kSetPerformance, JobCommand::kSave, JobCommand::kClose};
  for (size_t s = 0; s < states.size(); ++s) {
    const std::string name = states[s];
    CHECK(state_name(api::JobState(s)) == name);
    const auto& row = doc.at("table").at(name);
    for (size_t e = 0; e < 6; ++e) {
      const std::string cell = row[e];
      const api::Code got = command_result(api::JobState(s), cmds[e]);
      if (cell[0] == '!') {
        const std::string code = cell.substr(1);
        const bool match = (code == "busy" && got == api::Code::kBusy) ||
                           (code == "invalid_argument" && got == api::Code::kInvalidArgument) ||
                           (code == "stale" && got == api::Code::kStale);
        if (!match) gs::test::report(__FILE__, __LINE__, name + " x " + std::to_string(e) + ": " + cell);
      } else {
        if (got != api::Code::kOk)
          gs::test::report(__FILE__, __LINE__, name + " x " + std::to_string(e) + " rejected");
      }
    }
    CHECK(solution_available(api::JobState(s)) == doc.at("solution_available").at(name).get<bool>());
  }
}

TEST(app_job_model_build_go_finish) {
  JobModel m("hu_postflop_stub");
  CHECK(m.state() == api::JobState::kEmpty);
  CHECK(m.can(JobCommand::kBuild));
  CHECK(!m.can(JobCommand::kGo));
  CHECK(m.solution() == nullptr);
  CHECK(m.go({}).code == api::Code::kInvalidArgument);
  CHECK(m.build("", {}).ok());  // the stub's default S3 spot
  CHECK_NEAR(m.poll_interval_s(), 0.1, 1e-12);
  bool rebuilt = false;
  CHECK(test::wait_until(10, [&] {
    rebuilt |= m.poll().rebuilt;
    return m.state() == api::JobState::kReady;
  }));
  CHECK(rebuilt);
  CHECK_EQ(m.build_generation(), uint64_t(1));
  const SolutionRef s1 = m.solution();
  CHECK(s1 != nullptr);
  CHECK(m.solution() == s1);  // the same object for the life of the build
  bool ok_line = false;
  for (const auto& l : m.log()) ok_line |= l == "Build tree OK!";
  CHECK(ok_line);
  CHECK(m.can(JobCommand::kGo));
  CHECK(!m.can(JobCommand::kStop));
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 30;
  CHECK(m.go(t).ok());
  bool saw_running = false;
  CHECK(test::wait_until(20, [&] {
    m.poll();
    saw_running |= m.state() == api::JobState::kRunning;
    return m.state() == api::JobState::kFinished;
  }));
  CHECK_EQ(m.progress().iteration, 30u);
  CHECK(m.status_line().rfind("it 30", 0) == 0);
  CHECK(m.status_line().find("finished") != std::string::npos);
  CHECK(m.metric("exploitability_pct").has_value());
  CHECK(!m.metric("no_such_metric").has_value());
  CHECK_NEAR(m.poll_interval_s(), 1.0, 1e-12);
  (void)saw_running;  // a 30-iteration stub solve may finish between polls
}

TEST(app_job_model_stale_setup_blocks_go) {
  JobModel m("hu_postflop_stub");
  m.set_setup_edited();  // nothing built yet: not stale
  CHECK(!m.stale());
  CHECK(m.build("", {}).ok());
  CHECK(test::wait_until(10, [&] {
    m.poll();
    return m.state() == api::JobState::kReady;
  }));
  m.set_setup_edited();
  CHECK(m.stale());
  CHECK(!m.can(JobCommand::kGo));
  CHECK(m.go({}).code == api::Code::kStale);
  CHECK(m.build("", {}).ok());
  CHECK(!m.stale());
  CHECK(m.solution() == nullptr);  // the rebuild is pending
  CHECK(test::wait_until(10, [&] {
    m.poll();
    return m.state() == api::JobState::kReady && m.build_generation() == 2;
  }));
  CHECK(m.solution() != nullptr);
}

TEST(app_job_model_failed_build) {
  JobModel m("hu_postflop_stub");
  CHECK(m.build("{not json", {}).ok());  // accepted; the worker fails it
  CHECK(test::wait_until(10, [&] {
    m.poll();
    return m.state() == api::JobState::kFailed;
  }));
  CHECK(!m.last_error().ok());
  CHECK(m.status_line().rfind("Failed", 0) == 0);
  CHECK(m.solution() == nullptr);
  JobModel bad("no_such_engine");
  CHECK(bad.build("", {}).code == api::Code::kNotFound);
}
