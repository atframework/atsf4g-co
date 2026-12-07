// Copyright 2026 atframework

#include <atframe/atapp.h>
#include <atframework/testing/mock_db.h>
#include <atframework/testing/runtime.h>
#include <common/file_system.h>

#include <chrono>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "frame/test_macros.h"
#include "rpc/db/local_db_interface.atfw.gen.h"
#include "rpc/rpc_context.h"
#include "rpc/telemetry/exporter/prometheus_file_exporter.h"

#if defined(ATFRAMEWORK_UTILS_ENABLE_EXCEPTION) && ATFRAMEWORK_UTILS_ENABLE_EXCEPTION
#  include <opentelemetry/sdk/metrics/export/metric_producer.h>
#  include <opentelemetry/sdk/resource/resource.h>
#endif

namespace {
#if defined(ATFRAMEWORK_UTILS_ENABLE_EXCEPTION) && ATFRAMEWORK_UTILS_ENABLE_EXCEPTION
constexpr char kTelemetrySinkName[] = "telemetry-test";
constexpr char kFileExportLog[] = "[Prometheus File] Generate file path";

class scoped_log_environment {
 public:
  ~scoped_log_environment() {
    for (const auto &entry : entries_) {
      set_value(entry.first, entry.second.empty() ? nullptr : entry.second.c_str());
    }
  }

  bool set(const char *name, const char *value) {
    entries_.emplace_back(name, atfw::util::file_system::getenv(name));
    return set_value(name, value) == 0;
  }

 private:
  static int set_value(const char *name, const char *value) {
#  if defined(_WIN32)
    return _putenv_s(name, value ? value : "");
#  else
    return value ? setenv(name, value, 1) : unsetenv(name);
#  endif
  }

  std::vector<std::pair<const char *, std::string>> entries_;
};

struct telemetry_log_observations {
  int32_t allocation_failures = 0;
  std::string received_message;
};

static int install_telemetry_test_sink(atfw::testing::runtime &test,
                                       const std::shared_ptr<telemetry_log_observations> &observations) {
  const bool registered =
      test.get_app()->add_log_sink_maker(kTelemetrySinkName,
                                         [observations](auto &, int32_t, const auto &, const auto &,
                                                        const auto &) -> atfw::util::log::log_wrapper::log_handler_t {
                                           return [observations](const atfw::util::log::log_wrapper::caller_info_t &,
                                                                 atfw::util::nostd::string_view content) {
                                             if (content.find(kFileExportLog) == atfw::util::nostd::string_view::npos) {
                                               return;
                                             }
                                             if (observations->allocation_failures == 0) {
                                               ++observations->allocation_failures;
                                               throw std::bad_alloc{};
                                             }
                                             observations->received_message.assign(content.data(), content.size());
                                           };
                                         });
  return registered ? 0 : -1;
}

static void expect_telemetry_logging_survives_bad_alloc(const telemetry_log_observations &observations) {
  // The exporter logs through the same OpenTelemetry singleton as server_frame.dll.
  // An empty path makes it report a file error without opening a file or using the network.
  rpc::telemetry::exporter::metrics::PrometheusFileExporterOptions options;
  options.file_pattern.clear();
  options.flush_interval = std::chrono::microseconds{0};
  rpc::telemetry::exporter::metrics::PrometheusFileExporter exporter{options};
  opentelemetry::sdk::metrics::ResourceMetrics metrics{};
  metrics.resource_ = &opentelemetry::sdk::resource::Resource::GetEmpty();
  const auto result = exporter.Export(metrics);
  CASE_EXPECT_TRUE(result == opentelemetry::sdk::common::ExportResult::kSuccess);
  CASE_EXPECT_EQ(1, observations.allocation_failures);
  CASE_EXPECT_TRUE(observations.received_message.find(kFileExportLog) != std::string::npos);
}
#endif

int32_t run_tracer_task(atfw::testing::runtime &test, gsl::string_view name) {
  auto task = test.run_task(name, std::chrono::seconds{2}, [name](rpc::context &ctx) -> rpc::result_code_type {
    // A tracer can always be started in a fixture: with no exporter configured it is a noop span, with
    // file-only exporters it is exported through the real provider chain (see the telemetry section of
    // doc/docs/development/rpc-unit-test.md).
    rpc::telemetry::trace_start_option trace_option;
    rpc::telemetry::tracer tracer = ctx.make_tracer(name, std::move(trace_option));
    RPC_RETURN_CODE(0);
  });
  if (task.empty()) {
    return -1;
  }
  auto result = test.wait(task, std::chrono::seconds{5});
  if (!result.task_exited) {
    return -2;
  }
  return result.result_code;
}

int32_t run_generated_db_tracer_task(atfw::testing::runtime &test) {
  auto task =
      test.run_task("generated-db-trace", std::chrono::seconds{2}, [](rpc::context &ctx) -> rpc::result_code_type {
        rpc::shared_message<PROJECT_NAMESPACE_ID::table_login_auth> record{ctx};
        uint64_t version = 0;
        int32_t result = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::login_auth::get_all(ctx, 11, "openid-trace", *record, version));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND, result);

        record->set_account_type(11);
        record->set_open_id("openid-trace");
        record->set_user_id(1001);
        result = RPC_AWAIT_CODE_RESULT(rpc::db::login_auth::replace(ctx, record, version));
        CASE_EXPECT_EQ(0, result);

        std::vector<rpc::db::async_jobs::table_user_async_jobs_list_message> jobs;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::async_jobs::get_all(ctx, 7, 1001, 1, jobs));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND, result);

        result = RPC_AWAIT_CODE_RESULT(rpc::db::login_auth::remove_all(ctx, 11, "openid-trace"));
        CASE_EXPECT_EQ(0, result);
        RPC_RETURN_CODE(0);
      });
  if (task.empty()) {
    return -1;
  }
  auto result = test.wait(task, std::chrono::seconds{5});
  if (!result.task_exited) {
    return -2;
  }
  return result.result_code;
}
}  // namespace

// server_frame component: file-only exporters (otlp_file) go through the real telemetry provider chain and
// write into the case working directory inside the build tree, with no outbound connection (8.9). This case
// runs before telemetry_default_noop_no_network because the opentelemetry provider chain is process-lifetime:
// the first fixture's exporter configuration is the one that takes effect.
CASE_TEST(server_frame_unit_test, telemetry_file_only_export) {
  const std::string trace_file = "telemetry-export-test.trace.log";
  atfw::util::file_system::remove(trace_file.c_str());

  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::db};
  options.telemetry_otlp_file_pattern = "telemetry-export-test";
#if defined(ATFRAMEWORK_UTILS_ENABLE_EXCEPTION) && ATFRAMEWORK_UTILS_ENABLE_EXCEPTION
  scoped_log_environment environment;
  const bool configured =
      environment.set("ATAPP_LOGIC_TELEMETRY_OPENTELEMETRY_LOG_LEVEL", "debug") &&
      environment.set("ATAPP_LOGIC_TELEMETRY_OPENTELEMETRY_LOG_CATEGORY_0_NAME", "internal") &&
      environment.set("ATAPP_LOGIC_TELEMETRY_OPENTELEMETRY_LOG_INTERNAL_0_TYPE", kTelemetrySinkName);
  CASE_EXPECT_TRUE(configured);
  if (!configured) {
    return;
  }
  auto observations = std::make_shared<telemetry_log_observations>();
  options.setup_callback = [observations](atfw::testing::runtime &runtime) {
    return install_telemetry_test_sink(runtime, observations);
  };
#endif
  const int start_result = test.start(options);
  CASE_EXPECT_EQ(0, start_result);
  if (start_result != 0 || !test.is_running()) {
    CASE_MSG_INFO() << "runtime start failed: " << test.get_diagnostic() << '\n';
    return;
  }
  test.db().register_message_type<PROJECT_NAMESPACE_ID::table_login_auth>();
  test.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();

#if defined(ATFRAMEWORK_UTILS_ENABLE_EXCEPTION) && ATFRAMEWORK_UTILS_ENABLE_EXCEPTION
  expect_telemetry_logging_survives_bad_alloc(*observations);
#endif
  CASE_EXPECT_EQ(0, static_cast<int>(run_tracer_task(test, "rpc-unit-test/file-only")));
  CASE_EXPECT_EQ(0, static_cast<int>(run_generated_db_tracer_task(test)));
  CASE_EXPECT_EQ(0, test.stop());

  CASE_EXPECT_TRUE(atfw::util::file_system::is_exist(trace_file.c_str()));
  std::string content;
  if (atfw::util::file_system::get_file_content(content, trace_file.c_str(), true)) {
    CASE_EXPECT_TRUE(!content.empty());
    CASE_EXPECT_TRUE(content.find("rpc-unit-test/file-only") != std::string::npos);
    CASE_EXPECT_TRUE(content.find("rpc.db.login_auth/get_all") != std::string::npos);
    CASE_EXPECT_TRUE(content.find("rpc.db.login_auth/replace") != std::string::npos);
    CASE_EXPECT_TRUE(content.find("rpc.db.login_auth/remove_all") != std::string::npos);
    CASE_EXPECT_TRUE(content.find("rpc.db.async_jobs/get_all") != std::string::npos);
  } else {
    CASE_EXPECT_TRUE(false);
  }
  atfw::util::file_system::remove(trace_file.c_str());
}

// server_frame component: the default fixture writes no logic.telemetry section, so trace/metrics/logs fall
// back to noop providers and never touch the network; starting a tracer neither fails nor crashes (8.9).
CASE_TEST(server_frame_unit_test, telemetry_default_noop_no_network) {
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  if (0 != test.start(options) || !test.is_running()) {
    CASE_MSG_INFO() << "runtime start failed: " << test.get_diagnostic() << '\n';
    return;
  }

  CASE_EXPECT_EQ(0, static_cast<int>(run_tracer_task(test, "rpc-unit-test/noop")));
  CASE_EXPECT_EQ(0, test.stop());
}

// server_frame component: outbound (otlp_grpc/otlp_http/prometheus_push) and inbound (prometheus_pull)
// exporters are forbidden in unit tests; start() must fail fast with a diagnostic (8.9).
CASE_TEST(server_frame_unit_test, telemetry_forbidden_exporters_fail_fast) {
  atfw::testing::runtime test;

  atfw::testing::runtime_options options;
  options.telemetry_otlp_grpc_endpoint = "127.0.0.1:4317";
  CASE_EXPECT_TRUE(0 != test.start(options));
  CASE_EXPECT_TRUE(test.get_diagnostic().find("telemetry_otlp_grpc_endpoint") != std::string::npos);
  CASE_EXPECT_TRUE(!test.is_running());

  options = atfw::testing::runtime_options{};
  options.telemetry_otlp_http_endpoint = "http://127.0.0.1:4318";
  CASE_EXPECT_TRUE(0 != test.start(options));
  CASE_EXPECT_TRUE(test.get_diagnostic().find("telemetry_otlp_http_endpoint") != std::string::npos);

  options = atfw::testing::runtime_options{};
  options.telemetry_prometheus_push_host = "127.0.0.1";
  CASE_EXPECT_TRUE(0 != test.start(options));
  CASE_EXPECT_TRUE(test.get_diagnostic().find("telemetry_prometheus_push_host") != std::string::npos);

  options = atfw::testing::runtime_options{};
  options.telemetry_prometheus_pull_url = "http://127.0.0.1:9090/metrics";
  CASE_EXPECT_TRUE(0 != test.start(options));
  CASE_EXPECT_TRUE(test.get_diagnostic().find("telemetry_prometheus_pull_url") != std::string::npos);
}
