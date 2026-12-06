// Copyright 2026 atframework

#include <atframework/testing/mock_db.h>

#include <log/log_wrapper.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/svr.const.err.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <memory/object_allocator.h>

#include <dispatcher/db_msg_dispatcher.h>

#include <rpc/unit_test/mock_engine_bridge.h>

// windows.h (pulled in through the dispatcher/uv headers) defines GetMessage as a macro, which
// breaks the protobuf Reflection accessor below.
#if defined(GetMessage)
#  undef GetMessage
#endif

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace atframework {
namespace testing {

namespace {
bool is_integer_field(const google::protobuf::FieldDescriptor &fd) noexcept {
  switch (fd.cpp_type()) {
    case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
    case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
      return true;
    default:
      return false;
  }
}

int64_t get_integer_field(const google::protobuf::Message &msg, const google::protobuf::FieldDescriptor &fd) {
  const google::protobuf::Reflection *reflect = msg.GetReflection();
  switch (fd.cpp_type()) {
    case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
      return static_cast<int64_t>(reflect->GetInt32(msg, &fd));
    case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
      return reflect->GetInt64(msg, &fd);
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
      return static_cast<int64_t>(reflect->GetUInt32(msg, &fd));
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
      return static_cast<int64_t>(reflect->GetUInt64(msg, &fd));
    default:
      return 0;
  }
}

void set_integer_field(google::protobuf::Message &msg, const google::protobuf::FieldDescriptor &fd, int64_t value) {
  const google::protobuf::Reflection *reflect = msg.GetReflection();
  switch (fd.cpp_type()) {
    case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
      reflect->SetInt32(&msg, &fd, static_cast<int32_t>(value));
      break;
    case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
      reflect->SetInt64(&msg, &fd, value);
      break;
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
      reflect->SetUInt32(&msg, &fd, static_cast<uint32_t>(value));
      break;
    case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
      reflect->SetUInt64(&msg, &fd, static_cast<uint64_t>(value));
      break;
    default:
      break;
  }
}

// Overwrite in `dst` exactly the fields present in `src` (the field set rpc::db::pack_message would
// HSET). Repeated fields cannot cross the pack path and are skipped, mirroring it.
void copy_present_fields(google::protobuf::Message &dst, const google::protobuf::Message &src) {
  const google::protobuf::Reflection *reflect = src.GetReflection();
  std::vector<const google::protobuf::FieldDescriptor *> fds;
  reflect->ListFields(src, &fds);
  for (const google::protobuf::FieldDescriptor *fd : fds) {
    if (fd->is_repeated()) {
      continue;
    }
    switch (fd->cpp_type()) {
      case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
        reflect->SetInt32(&dst, fd, reflect->GetInt32(src, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
        reflect->SetInt64(&dst, fd, reflect->GetInt64(src, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
        reflect->SetUInt32(&dst, fd, reflect->GetUInt32(src, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
        reflect->SetUInt64(&dst, fd, reflect->GetUInt64(src, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_ENUM:
        reflect->SetEnumValue(&dst, fd, reflect->GetEnumValue(src, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_BOOL:
        reflect->SetBool(&dst, fd, reflect->GetBool(src, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_STRING:
        reflect->SetString(&dst, fd, reflect->GetString(src, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE:
        reflect->MutableMessage(&dst, fd)->CopyFrom(reflect->GetMessage(src, fd));
        break;
      default:
        break;
    }
  }
}
}  // namespace

mock_db::mock_db() = default;
mock_db::~mock_db() { unbind(); }

bool mock_db::is_active() const noexcept { return bound_; }

void mock_db::register_message_factory(gsl::string_view full_name, message_factory_t factory) {
  factories_[std::string{full_name}] = std::move(factory);
}

void mock_db::set_now(clock::time_point now) {
  clock_overridden_ = true;
  now_override_ = now;
}

void mock_db::advance(clock::duration offset) { set_now(now() + offset); }

mock_db::clock::time_point mock_db::now() const {
  if (clock_overridden_) {
    return now_override_;
  }
  return clock::now();
}

bool mock_db::is_expired(bool has_expire, clock::time_point expire_at) const {
  return has_expire && expire_at <= now();
}

mock_db::kv_record *mock_db::find_live_kv(gsl::string_view key) {
  auto iter = kv_records_.find(std::string{key});
  if (iter == kv_records_.end()) {
    return nullptr;
  }
  if (is_expired(iter->second.has_expire, iter->second.expire_at)) {
    kv_records_.erase(iter);
    return nullptr;
  }
  return &iter->second;
}

mock_db::kl_record *mock_db::find_live_kl(gsl::string_view key) {
  auto iter = kl_records_.find(std::string{key});
  if (iter == kl_records_.end()) {
    return nullptr;
  }
  if (is_expired(iter->second.has_expire, iter->second.expire_at)) {
    kl_records_.erase(iter);
    return nullptr;
  }
  return &iter->second;
}

mock_db::km_record *mock_db::find_live_km(gsl::string_view key) {
  auto iter = km_records_.find(std::string{key});
  if (iter == km_records_.end()) {
    return nullptr;
  }
  if (is_expired(iter->second.has_expire, iter->second.expire_at)) {
    km_records_.erase(iter);
    return nullptr;
  }
  return &iter->second;
}

bool mock_db::has_key(gsl::string_view key) const {
  // const cast is safe: expiry evaluation is a read-only view of the logical state.
  mock_db &self = const_cast<mock_db &>(*this);
  return nullptr != self.find_live_kv(key) || nullptr != self.find_live_kl(key) || nullptr != self.find_live_km(key);
}

size_t mock_db::key_count() const {
  size_t ret = 0;
  for (const auto &record : kv_records_) {
    if (!is_expired(record.second.has_expire, record.second.expire_at)) {
      ++ret;
    }
  }
  for (const auto &record : kl_records_) {
    if (!is_expired(record.second.has_expire, record.second.expire_at)) {
      ++ret;
    }
  }
  for (const auto &record : km_records_) {
    if (!is_expired(record.second.has_expire, record.second.expire_at)) {
      ++ret;
    }
  }
  return ret;
}

uint64_t mock_db::get_version(gsl::string_view key) const {
  auto iter = kv_records_.find(std::string{key});
  if (iter != kv_records_.end() && !is_expired(iter->second.has_expire, iter->second.expire_at)) {
    return iter->second.version;
  }
  auto km_iter = km_records_.find(std::string{key});
  if (km_iter != km_records_.end() && !is_expired(km_iter->second.has_expire, km_iter->second.expire_at)) {
    return km_iter->second.version;
  }
  return 0;
}

void mock_db::erase_key(gsl::string_view key) {
  kv_records_.erase(std::string{key});
  kl_records_.erase(std::string{key});
  km_records_.erase(std::string{key});
}

bool mock_db::get_raw_kv(gsl::string_view key, kv_raw_entry &output) {
  kv_record *record = find_live_kv(key);
  if (nullptr == record) {
    return false;
  }
  output.type_name = record->type_name;
  output.data = record->data;
  output.version = record->version;
  output.has_expire = record->has_expire;
  output.expire_at = record->expire_at;
  return true;
}

void mock_db::set_raw_kv(gsl::string_view key, gsl::string_view type_name, gsl::string_view data, uint64_t version) {
  auto &record = kv_records_[std::string{key}];
  record.type_name = std::string{type_name.data(), type_name.size()};
  record.data = std::string{data.data(), data.size()};
  record.version = version;
}

bool mock_db::get_raw_kl(gsl::string_view key, std::vector<kl_raw_entry> &output) {
  output.clear();
  kl_record *record = find_live_kl(key);
  if (nullptr == record) {
    return false;
  }
  output.reserve(record->entries.size());
  for (const auto &entry : record->entries) {
    output.push_back(kl_raw_entry{entry.index, entry.type_name, entry.data});
  }
  return true;
}

uint64_t mock_db::append_raw_kl(gsl::string_view key, gsl::string_view type_name, gsl::string_view data) {
  auto &record = kl_records_[std::string{key}];
  uint64_t index = record.next_index++;
  record.entries.push_back(
      kl_entry{index, std::string{type_name.data(), type_name.size()}, std::string{data.data(), data.size()}});
  return index;
}

bool mock_db::get_raw_km(gsl::string_view key, std::vector<km_raw_entry> &output) {
  output.clear();
  km_record *record = find_live_km(key);
  if (nullptr == record) {
    return false;
  }
  output.reserve(record->entries.size());
  for (const auto &entry : record->entries) {
    output.push_back(km_raw_entry{entry.first, entry.second.type_name, entry.second.data});
  }
  return true;
}

void mock_db::set_raw_km(gsl::string_view key, gsl::string_view map_key, gsl::string_view type_name,
                         gsl::string_view data, uint64_t version) {
  km_record &record = km_records_[std::string{key}];
  if (map_key.empty()) {
    record.entries.clear();
    record.version = version;
    return;
  }
  record.entries[std::string{map_key}] =
      km_entry{std::string{type_name.data(), type_name.size()}, std::string{data.data(), data.size()}};
  record.version = version;
}

void mock_db::set_raw_ttl(gsl::string_view key, clock::time_point expire_at) {
  // TTL applies to whichever record kind exists for the key (mirrors EXPIRE semantics).
  kv_record *kv = find_live_kv(key);
  if (nullptr != kv) {
    kv->has_expire = true;
    kv->expire_at = expire_at;
  }
  kl_record *kl = find_live_kl(key);
  if (nullptr != kl) {
    kl->has_expire = true;
    kl->expire_at = expire_at;
  }
  km_record *km = find_live_km(key);
  if (nullptr != km) {
    km->has_expire = true;
    km->expire_at = expire_at;
  }
}

void mock_db::clear() {
  kv_records_.clear();
  kl_records_.clear();
  km_records_.clear();
  calls_.clear();
  diagnostic_.clear();
}

const db_request_record *mock_db::call_at(size_t index) const {
  if (index >= calls_.size()) {
    return nullptr;
  }
  return &calls_[index];
}

size_t mock_db::calls(op_type op) const {
  size_t ret = 0;
  for (const auto &call : calls_) {
    if (call.op == op) {
      ++ret;
    }
  }
  return ret;
}

size_t mock_db::calls(gsl::string_view table_name) const {
  size_t ret = 0;
  for (const auto &call : calls_) {
    if (call.table_name == table_name) {
      ++ret;
    }
  }
  return ret;
}

size_t mock_db::calls(gsl::string_view table_name, op_type op) const {
  size_t ret = 0;
  for (const auto &call : calls_) {
    if (call.table_name == table_name && call.op == op) {
      ++ret;
    }
  }
  return ret;
}

const db_request_record *mock_db::last_call(gsl::string_view table_name) const {
  for (auto iter = calls_.rbegin(); iter != calls_.rend(); ++iter) {
    if (iter->table_name == table_name) {
      return &(*iter);
    }
  }
  return nullptr;
}

db_table_rule_handle mock_db::mock_table(gsl::string_view table_name) {
  if (table_name.empty()) {
    diagnostic_ = "mock_table: empty table name";
    return db_table_rule_handle{};
  }
  auto rule = std::make_shared<detail::db_table_rule_state>();
  rule->table_name = std::string{table_name.data(), table_name.size()};
  table_rules_.push_back(rule);
  return db_table_rule_handle{std::move(rule)};
}

std::string mock_db::extract_table_name(gsl::string_view key) const {
  size_t offset = 0;
  auto dispatcher = db_msg_dispatcher::me();
  if (dispatcher && !dispatcher->get_record_prefix().empty()) {
    const std::string &prefix = dispatcher->get_record_prefix();
    if (key.size() <= prefix.size() + 1 || 0 != key.compare(0, prefix.size(), prefix.data()) ||
        key[prefix.size()] != '-') {
      return std::string{};
    }
    offset = prefix.size() + 1;
  }
  size_t separator = key.find(':', offset);
  if (gsl::string_view::npos == separator || separator == offset) {
    return std::string{};
  }
  return std::string{key.substr(offset, separator - offset)};
}

db_table_rule_handle::db_table_rule_handle(std::shared_ptr<detail::db_table_rule_state> rule)
    : rule_(std::move(rule)) {}

db_table_rule_handle::~db_table_rule_handle() { reset(); }

db_table_rule_handle::db_table_rule_handle(db_table_rule_handle &&other) noexcept : rule_(std::move(other.rule_)) {}

db_table_rule_handle &db_table_rule_handle::operator=(db_table_rule_handle &&other) noexcept {
  reset();
  rule_ = std::move(other.rule_);
  return *this;
}

void db_table_rule_handle::reset() {
  if (rule_) {
    rule_->active = false;
    rule_.reset();
  }
}

db_table_rule_handle &db_table_rule_handle::on(op_type op, db_table_handler fn) {
  if (rule_) {
    if (fn) {
      rule_->op_handlers[static_cast<int32_t>(op)] = std::move(fn);
    } else {
      rule_->op_handlers.erase(static_cast<int32_t>(op));
    }
  }
  return *this;
}

db_table_rule_handle &db_table_rule_handle::on_any(db_table_handler fn) {
  if (rule_) {
    rule_->any_handler = std::move(fn);
  }
  return *this;
}

db_table_rule_handle &db_table_rule_handle::clear_handlers() {
  if (rule_) {
    rule_->op_handlers.clear();
    rule_->any_handler = nullptr;
  }
  return *this;
}

bool mock_db::make_output(
    rpc::context &ctx, const google::protobuf::Message &source,
    atfw::util::memory::strong_rc_ptr<rpc::shared_abstract_message<google::protobuf::Message>> &out) const {
  const absl::string_view full_name = source.GetDescriptor()->full_name();
  auto factory_iter = factories_.find(std::string{full_name.data(), full_name.size()});
  if (factory_iter == factories_.end() || !factory_iter->second) {
    FWLOGERROR("mock_db: no message factory registered for {}", full_name);
    return false;
  }
  auto message = factory_iter->second(ctx);
  message->CopyFrom(source);
  out = atfw::component::memory::stl::make_strong_rc<rpc::shared_abstract_message<google::protobuf::Message>>(
      std::move(message));
  return true;
}

int32_t mock_db::make_kl_entry(rpc::context &ctx, const google::protobuf::Message &source, uint64_t list_index,
                               db_key_list_message_result_t &out) const {
  out.list_index = list_index;
  out.version = 0;
  if (!make_output(ctx, source, out.message)) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

void mock_db::bind() {
  if (bound_) {
    return;
  }
  rpc::db::hash_table::set_hash_table_hook_for_unit_test(
      [this](const rpc::db::hash_table::unit_test_request &req, int32_t &result_code) {
        return handle(req, result_code);
      });
  bound_ = true;

  // Expose this engine to generated per-table typed handlers through the server-frame bridge, so
  // generated code never links the rpc-unit-test library. Generated code owns the handler slot; the
  // engine only keeps the clear closures so runtime teardown deactivates every typed handler.
  rpc::unit_test::mock_engine_bridge_t slots;
  slots.db_register_typed_handler = [this](gsl::string_view, int32_t, std::function<void()> clear_handler) {
    if (clear_handler) {
      typed_handler_clearers_.push_back(std::move(clear_handler));
    }
  };
  rpc::unit_test::merge_mock_engine_bridge_for_unit_test(std::move(slots));
}

void mock_db::unbind() {
  if (!bound_) {
    return;
  }
  rpc::db::hash_table::set_hash_table_hook_for_unit_test(nullptr);
  rpc::unit_test::clear_db_mock_engine_bridge_slots();
  bound_ = false;
  // Deactivate every typed per-interface handler installed by generated code (idempotent; RAII handles
  // may already have cleared some).
  for (auto &clear_handler : typed_handler_clearers_) {
    if (clear_handler) {
      clear_handler();
    }
  }
  typed_handler_clearers_.clear();
  // Uniform engine lifecycle contract: unbind resets all state so a runtime restart starts clean
  // (same as mock_ss/mock_dns).
  kv_records_.clear();
  kl_records_.clear();
  km_records_.clear();
  calls_.clear();
  diagnostic_.clear();
  clock_overridden_ = false;
  table_rules_.clear();
}

bool mock_db::handle(const rpc::db::hash_table::unit_test_request &req, int32_t &result_code) {
  std::string table_name = extract_table_name(req.key);

  int32_t res = PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  if (!table_name.empty() && apply_table_handlers(req, table_name, res)) {
    calls_.push_back(db_request_record{req.op, std::string{req.key}, std::move(table_name), res});
    result_code = res;
    return true;
  }

  switch (req.op) {
    case op_type::kv_get_all:
      res = on_kv_get_all(req);
      break;
    case op_type::kv_partly_get:
      res = on_kv_partly_get(req);
      break;
    case op_type::kv_set:
      res = on_kv_set(req);
      break;
    case op_type::kv_partly_set:
      res = on_kv_partly_set(req);
      break;
    case op_type::kv_insert:
      res = on_kv_insert(req);
      break;
    case op_type::kv_inc_field:
      res = on_kv_inc_field(req);
      break;
    case op_type::kl_get_all:
      res = on_kl_get_all(req);
      break;
    case op_type::kl_get_by_indexs:
      res = on_kl_get_by_indexs(req);
      break;
    case op_type::kl_update_by_index:
      res = on_kl_update_by_index(req);
      break;
    case op_type::kl_add_index:
      res = on_kl_add_index(req);
      break;
    case op_type::kl_remove_by_index:
      res = on_kl_remove_by_index(req);
      break;
    case op_type::km_get_all:
      res = on_km_get_all(req);
      break;
    case op_type::km_get_by_map_keys:
      res = on_km_get_by_map_keys(req);
      break;
    case op_type::km_replace_by_map_keys:
      res = on_km_replace_by_map_keys(req);
      break;
    case op_type::km_remove_by_map_keys:
      res = on_km_remove_by_map_keys(req);
      break;
    case op_type::remove_all:
      res = on_remove_all(req);
      break;
    case op_type::set_ttl:
      res = on_set_ttl(req);
      break;
    case op_type::remove_ttl:
      res = on_remove_ttl(req);
      break;
    default:
      res = PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
      break;
  }

  calls_.push_back(db_request_record{req.op, std::string{req.key}, std::move(table_name), res});
  result_code = res;
  return true;
}

bool mock_db::apply_table_handlers(const rpc::db::hash_table::unit_test_request &req, gsl::string_view table_name,
                                   int32_t &result_code) {
  // Latest registered matching active rule wins.
  for (auto iter = table_rules_.rbegin(); iter != table_rules_.rend(); ++iter) {
    const auto &rule = *iter;
    if (!rule->active || table_name != rule->table_name) {
      continue;
    }
    const db_table_handler *handler = nullptr;
    auto op_iter = rule->op_handlers.find(static_cast<int32_t>(req.op));
    if (op_iter != rule->op_handlers.end() && op_iter->second) {
      handler = &op_iter->second;
    } else if (rule->any_handler) {
      handler = &rule->any_handler;
    }
    if (nullptr == handler) {
      // Rule matched but has no callback for this op: defer to the common mock layer (and shadow any
      // older rule for the same table).
      return false;
    }

    db_table_context context;
    context.op = req.op;
    context.key = req.key;
    context.table_name = table_name;
    context.rpc_context = req.ctx;
    context.input_table = req.store;
    if (nullptr != req.partly_get_fields && req.partly_get_field_count > 0) {
      context.partly_get_fields =
          gsl::span<const gsl::string_view>{req.partly_get_fields, static_cast<size_t>(req.partly_get_field_count)};
    }
    if (nullptr != req.partly_set_fields && req.partly_set_field_count > 0) {
      context.partly_set_fields =
          gsl::span<const google::protobuf::FieldDescriptor *const>{req.partly_set_fields, req.partly_set_field_count};
    }
    context.inc_field = req.inc_field;
    context.list_index = req.list_index;
    context.max_list_length = req.max_list_length;
    context.ttl_second = req.ttl_second;
    if (nullptr != req.map_keys && req.map_key_count > 0) {
      context.map_keys = gsl::span<const std::string>{req.map_keys, req.map_key_count};
    }
    context.map_entries = req.map_entries;
    context.kl_output = req.kl_output;
    context.km_output = req.km_output;
    context.inc_message = req.inc_message;

    if (!(*handler)(context)) {
      return false;
    }
    // Materialize kv read outputs exactly like the real wait/unpack path.
    if (nullptr != req.kv_output && context.output_table) {
      req.kv_output->message = context.output_table;
      req.kv_output->version = context.output_version;
    }
    if (nullptr != req.version) {
      *req.version = context.output_version;
    }
    result_code = context.return_code;
    return true;
  }
  return false;
}

int32_t mock_db::make_kv_output(const kv_record &record, rpc::context &ctx,
                                db_key_value_message_result_t *output) const {
  auto factory_iter = factories_.find(record.type_name);
  if (factory_iter == factories_.end() || !factory_iter->second) {
    FWLOGERROR("mock_db: no message factory registered for {}", record.type_name);
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }
  auto message = factory_iter->second(ctx);
  if (!message->ParseFromString(record.data)) {
    FWLOGERROR("mock_db: parse stored data of {} failed", record.type_name);
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }
  output->message =
      atfw::component::memory::stl::make_strong_rc<rpc::shared_abstract_message<google::protobuf::Message>>(
          std::move(message));
  output->version = record.version;
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::make_kl_output(const kl_entry &entry, rpc::context &ctx, db_key_list_message_result_t &output) const {
  output.list_index = entry.index;
  auto factory_iter = factories_.find(entry.type_name);
  if (factory_iter == factories_.end() || !factory_iter->second) {
    FWLOGERROR("mock_db: no message factory registered for {}", entry.type_name);
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }
  auto message = factory_iter->second(ctx);
  if (!message->ParseFromString(entry.data)) {
    FWLOGERROR("mock_db: parse stored data of {} failed", entry.type_name);
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }
  output.message =
      atfw::component::memory::stl::make_strong_rc<rpc::shared_abstract_message<google::protobuf::Message>>(
          std::move(message));
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_kv_get_all(const rpc::db::hash_table::unit_test_request &req) {
  kv_record *record = find_live_kv(req.key);
  if (nullptr == record || nullptr == req.kv_output || nullptr == req.ctx) {
    return PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND;
  }
  return make_kv_output(*record, *req.ctx, req.kv_output);
}

int32_t mock_db::on_kv_partly_get(const rpc::db::hash_table::unit_test_request &req) {
  kv_record *record = find_live_kv(req.key);
  if (nullptr == record || nullptr == req.kv_output || nullptr == req.ctx) {
    return PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND;
  }
  int32_t res = make_kv_output(*record, *req.ctx, req.kv_output);
  if (res < 0) {
    return res;
  }
  return filter_partly_fields(req);
}

int32_t mock_db::filter_partly_fields(const rpc::db::hash_table::unit_test_request &req) const {
  if (nullptr == req.partly_get_fields || nullptr == req.kv_output || !req.kv_output->message) {
    return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  }
  // Drop all fields that were not requested, keeping presence of the requested ones.
  google::protobuf::Message *message = req.kv_output->message->get();
  const google::protobuf::Descriptor *descriptor = message->GetDescriptor();
  const google::protobuf::Reflection *reflect = message->GetReflection();
  std::vector<const google::protobuf::FieldDescriptor *> requested;
  requested.reserve(static_cast<size_t>(req.partly_get_field_count));
  for (int32_t i = 0; i < req.partly_get_field_count; ++i) {
    const google::protobuf::FieldDescriptor *fd =
        descriptor->FindFieldByName({req.partly_get_fields[i].data(), req.partly_get_fields[i].size()});
    if (nullptr != fd) {
      requested.push_back(fd);
    }
  }
  for (int field_index = 0; field_index < descriptor->field_count(); ++field_index) {
    const google::protobuf::FieldDescriptor *fd = descriptor->field(field_index);
    if (std::find(requested.begin(), requested.end(), fd) == requested.end()) {
      reflect->ClearField(message, fd);
    }
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

bool mock_db::merge_stored_data(const kv_record *record, const google::protobuf::Message &store,
                                std::string &output) const {
  if (nullptr != record && !record->data.empty()) {
    std::unique_ptr<google::protobuf::Message> merged{store.New()};
    if (merged->ParseFromString(record->data)) {
      copy_present_fields(*merged, store);
      if (merged->SerializeToString(&output)) {
        return true;
      }
      return false;
    }
    // Stored bytes of another message type (or unparseable): fall back to a fresh record value.
  }

  return store.SerializeToString(&output);
}

int32_t mock_db::on_kv_set(const rpc::db::hash_table::unit_test_request &req) {
  if (nullptr == req.store) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }
  return write_kv(req, *req.store);
}

int32_t mock_db::on_kv_partly_set(const rpc::db::hash_table::unit_test_request &req) {
  if (nullptr == req.store || nullptr == req.partly_set_fields || req.partly_set_field_count == 0) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  // Only the listed fields reach the stored record; every other stored field survives, which is the
  // reason this write path exists. Fields the caller left unset are absent from the merge (the mock is
  // presence-based), unlike the real HSET that stores their default value.
  std::unique_ptr<google::protobuf::Message> partial{req.store->New()};
  const google::protobuf::Reflection *reflect = req.store->GetReflection();
  for (size_t i = 0; i < req.partly_set_field_count; ++i) {
    const google::protobuf::FieldDescriptor *fd = req.partly_set_fields[i];
    if (nullptr == fd || fd->is_repeated()) {
      continue;
    }
    switch (fd->cpp_type()) {
      case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
        reflect->SetInt32(partial.get(), fd, reflect->GetInt32(*req.store, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
        reflect->SetInt64(partial.get(), fd, reflect->GetInt64(*req.store, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
        reflect->SetUInt32(partial.get(), fd, reflect->GetUInt32(*req.store, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
        reflect->SetUInt64(partial.get(), fd, reflect->GetUInt64(*req.store, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_ENUM:
        reflect->SetEnumValue(partial.get(), fd, reflect->GetEnumValue(*req.store, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_BOOL:
        reflect->SetBool(partial.get(), fd, reflect->GetBool(*req.store, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_STRING:
        reflect->SetString(partial.get(), fd, reflect->GetString(*req.store, fd));
        break;
      case google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE:
        reflect->MutableMessage(partial.get(), fd)->CopyFrom(reflect->GetMessage(*req.store, fd));
        break;
      default:
        break;
    }
  }

  return write_kv(req, *partial);
}

int32_t mock_db::write_kv(const rpc::db::hash_table::unit_test_request &req, const google::protobuf::Message &store) {
  const absl::string_view store_full_name = store.GetDescriptor()->full_name();
  const std::string type_name{store_full_name.data(), store_full_name.size()};
  kv_record *record = find_live_kv(req.key);
  if (req.partly_set_require_existing && record == nullptr) {
    return PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND;
  }

  if (nullptr == req.version) {
    // Plain HSET: merge the present fields and keep the CAS version untouched.
    std::string data;
    if (!merge_stored_data(record, store, data)) {
      return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
    }
    uint64_t old_version = nullptr == record ? 0 : record->version;
    kv_record &target = kv_records_[std::string{req.key}];
    target.type_name = type_name;
    target.data = std::move(data);
    target.version = old_version;
    return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  }

  // kCompareAndSetHashTable: the write is accepted when the record carries no CAS version yet, when
  // the expected version matches, or when the expected version is 0 (ignore the CAS check and force
  // the overwrite). The stored version is always bumped from the real one (real_version + 1), never
  // from the expected one; a conflict writes the stored version back without touching the record.
  uint64_t current_version = nullptr == record ? 0 : record->version;
  if (current_version != 0 && *req.version != 0 && current_version != *req.version) {
    *req.version = current_version;
    return PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION;
  }

  std::string data;
  if (!merge_stored_data(record, store, data)) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }
  bool has_expire = nullptr == record ? false : record->has_expire;
  clock::time_point expire_at = nullptr == record ? clock::time_point{} : record->expire_at;
  kv_record &target = kv_records_[std::string{req.key}];
  target.type_name = type_name;
  target.data = std::move(data);
  target.version = current_version + 1;
  target.has_expire = has_expire;
  target.expire_at = expire_at;
  *req.version = target.version;
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_kv_insert(const rpc::db::hash_table::unit_test_request &req) {
  if (nullptr == req.store || nullptr == req.version) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  // kInsertHashTable: only a record without a CAS version can be inserted. An already-versioned
  // record is rejected like the caller maps CAS_FAILED (EN_DB_KEY_EXISTS with the stored version
  // written back) and left untouched; a record that only carries unversioned data (no CAS_VERSION
  // field in the hash) still counts as absent for the script and is inserted into.
  kv_record *record = find_live_kv(req.key);
  uint64_t current_version = nullptr == record ? 0 : record->version;
  if (current_version != 0) {
    *req.version = current_version;
    return PROJECT_NAMESPACE_ID::err::EN_DB_KEY_EXISTS;
  }

  const absl::string_view store_full_name = req.store->GetDescriptor()->full_name();
  const std::string type_name{store_full_name.data(), store_full_name.size()};
  std::string data;
  if (!merge_stored_data(record, *req.store, data)) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }
  bool has_expire = nullptr == record ? false : record->has_expire;
  clock::time_point expire_at = nullptr == record ? clock::time_point{} : record->expire_at;
  kv_record &target = kv_records_[std::string{req.key}];
  target.type_name = type_name;
  target.data = std::move(data);
  target.version = current_version + 1;  // real_version is 0 here, so the version starts at 1
  target.has_expire = has_expire;
  target.expire_at = expire_at;
  *req.version = target.version;
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_kv_inc_field(const rpc::db::hash_table::unit_test_request &req) {
  if (nullptr == req.inc_message) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }
  const google::protobuf::FieldDescriptor *fd =
      req.inc_message->GetDescriptor()->FindFieldByName({req.inc_field.data(), req.inc_field.size()});
  if (nullptr == fd || !is_integer_field(*fd)) {
    FWLOGERROR("mock_db: inc field {} is not an integer field of {}", req.inc_field,
               req.inc_message->GetDescriptor()->full_name());
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }

  int64_t delta = get_integer_field(*req.inc_message, *fd);
  std::unique_ptr<google::protobuf::Message> instance{req.inc_message->New()};

  kv_record *record = find_live_kv(req.key);
  if (nullptr != record && !record->data.empty()) {
    if (!instance->ParseFromString(record->data)) {
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }
  }

  int64_t new_value = get_integer_field(*instance, *fd) + delta;
  set_integer_field(*instance, *fd, new_value);

  // HINCRBY creates the hash when missing and never touches CAS_VERSION.
  kv_record &target = kv_records_[std::string{req.key}];
  if (nullptr == record) {
    const absl::string_view inc_full_name = req.inc_message->GetDescriptor()->full_name();
    target.type_name = std::string{inc_full_name.data(), inc_full_name.size()};
    target.version = 0;
  }
  if (!instance->SerializeToString(&target.data)) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }

  // Mirror the real wait path: the unpack-produced message (containing only the incremented field)
  // is swapped into the caller message, so every other field is dropped.
  set_integer_field(*req.inc_message, *fd, new_value);
  const google::protobuf::Descriptor *inc_descriptor = req.inc_message->GetDescriptor();
  const google::protobuf::Reflection *inc_reflect = req.inc_message->GetReflection();
  for (int field_index = 0; field_index < inc_descriptor->field_count(); ++field_index) {
    const google::protobuf::FieldDescriptor *other_fd = inc_descriptor->field(field_index);
    if (other_fd != fd) {
      inc_reflect->ClearField(req.inc_message, other_fd);
    }
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_kl_get_all(const rpc::db::hash_table::unit_test_request &req) {
  kl_record *record = find_live_kl(req.key);
  if (nullptr == record || record->entries.empty() || nullptr == req.kl_output || nullptr == req.ctx) {
    return PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND;
  }

  req.kl_output->clear();
  req.kl_output->reserve(record->entries.size());
  for (const auto &entry : record->entries) {
    req.kl_output->emplace_back();
    int32_t res = make_kl_output(entry, *req.ctx, req.kl_output->back());
    if (res < 0) {
      return res;
    }
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_kl_get_by_indexs(const rpc::db::hash_table::unit_test_request &req) {
  if (nullptr == req.kl_output || nullptr == req.ctx) {
    return PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND;
  }

  // One slot per requested index, in request order. A missing key behaves like the real HMGET: an
  // all-NIL reply, so every slot gets a null message and the call succeeds.
  kl_record *record = find_live_kl(req.key);
  req.kl_output->clear();
  req.kl_output->reserve(req.list_index.size());
  for (uint64_t index : req.list_index) {
    req.kl_output->emplace_back();
    db_key_list_message_result_t &slot = req.kl_output->back();
    slot.list_index = index;
    if (nullptr == record) {
      continue;
    }
    auto entry_iter = std::find_if(record->entries.begin(), record->entries.end(),
                                   [index](const kl_entry &entry) { return entry.index == index; });
    if (entry_iter == record->entries.end()) {
      continue;
    }
    int32_t res = make_kl_output(*entry_iter, *req.ctx, slot);
    if (res < 0) {
      return res;
    }
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_kl_update_by_index(const rpc::db::hash_table::unit_test_request &req) {
  if (nullptr == req.store || req.list_index.empty()) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  std::string data;
  if (!req.store->SerializeToString(&data)) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }
  const absl::string_view store_full_name = req.store->GetDescriptor()->full_name();
  const std::string type_name{store_full_name.data(), store_full_name.size()};
  uint64_t index = req.list_index.front();

  // Purge a lazily-expired record first: a write to an expired key must create a fresh record without
  // the stale TTL (Redis semantics), not revive the dead record.
  (void)find_live_kl(req.key);
  kl_record &record = kl_records_[std::string{req.key}];
  auto entry_iter = std::find_if(record.entries.begin(), record.entries.end(),
                                 [index](const kl_entry &entry) { return entry.index == index; });
  if (entry_iter == record.entries.end()) {
    record.entries.push_back(kl_entry{index, type_name, std::move(data)});
  } else {
    entry_iter->type_name = type_name;
    entry_iter->data = std::move(data);
  }
  // Keep next_index ahead of any explicitly-written index to avoid collisions on subsequent add_index.
  if (index >= record.next_index) {
    record.next_index = index + 1;
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_kl_add_index(const rpc::db::hash_table::unit_test_request &req) {
  if (nullptr == req.store) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  std::string data;
  if (!req.store->SerializeToString(&data)) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }

  // Purge a lazily-expired record first (same as on_kl_update_by_index): appending to an expired key
  // starts a fresh record without the stale TTL.
  (void)find_live_kl(req.key);
  kl_record &record = kl_records_[std::string{req.key}];
  // kAddListIndexHashTable counts every hash field including the monotonic counter, so eviction runs
  // when the data entries reach max_list_length (entries >= max, even for max 0: one entry is kept)
  // and removes exactly one entry before the new index is allocated — the entry with the smallest
  // index, which is not necessarily the oldest insertion position after update/remove operations.
  if (!record.entries.empty() && req.max_list_length != 0 && record.entries.size() >= req.max_list_length) {
    auto min_iter = std::min_element(record.entries.begin(), record.entries.end(),
                                     [](const kl_entry &l, const kl_entry &r) { return l.index < r.index; });
    record.entries.erase(min_iter);
    if (record.entries.size() >= req.max_list_length) {
      min_iter = std::min_element(record.entries.begin(), record.entries.end(),
                                       [](const kl_entry &l, const kl_entry &r) { return l.index < r.index; });
      record.entries.erase(min_iter);
    }
  }
  const absl::string_view store_full_name = req.store->GetDescriptor()->full_name();
  record.entries.push_back(
      kl_entry{record.next_index, std::string{store_full_name.data(), store_full_name.size()}, std::move(data)});
  ++record.next_index;
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_kl_remove_by_index(const rpc::db::hash_table::unit_test_request &req) {
  kl_record *record = find_live_kl(req.key);
  if (nullptr == record) {
    return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  }
  record->entries.erase(std::remove_if(record->entries.begin(), record->entries.end(),
                                       [&req](const kl_entry &entry) {
                                         return std::find(req.list_index.begin(), req.list_index.end(), entry.index) !=
                                                req.list_index.end();
                                       }),
                        record->entries.end());
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::make_km_entry(rpc::context &ctx, gsl::string_view type_name, gsl::string_view data,
                               db_key_map_message_result_t &out) const {
  auto factory_iter = factories_.find(std::string{type_name});
  if (factory_iter == factories_.end() || !factory_iter->second) {
    FWLOGERROR("mock_db: no message factory registered for {}", std::string{type_name});
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }
  auto message = factory_iter->second(ctx);
  if (!message->ParseFromString(std::string{data})) {
    FWLOGERROR("mock_db: parse stored data of {} failed", std::string{type_name});
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }
  out.message = atfw::component::memory::stl::make_strong_rc<rpc::shared_abstract_message<google::protobuf::Message>>(
      std::move(message));
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_km_get_all(const rpc::db::hash_table::unit_test_request &req) {
  if (nullptr == req.km_output || nullptr == req.ctx) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  km_record *record = find_live_km(req.key);
  if (nullptr == record) {
    // An absent key reports no version, same as HGETALL returning an empty array.
    if (nullptr != req.version) {
      *req.version = 0;
    }
    return PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND;
  }

  for (const auto &entry : record->entries) {
    db_key_map_message_result_t output;
    int32_t res =
        make_km_entry(*req.ctx, gsl::string_view{entry.second.type_name}, gsl::string_view{entry.second.data}, output);
    if (res < 0) {
      return res;
    }
    req.km_output->push_back(std::move(output));
  }
  if (nullptr != req.version) {
    *req.version = record->version;
  }
  // A key that only holds the CAS field yields an empty record set, which the production unpack path
  // reports as "not found".
  if (req.km_output->empty()) {
    return PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND;
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_km_get_by_map_keys(const rpc::db::hash_table::unit_test_request &req) {
  if (nullptr == req.km_output || nullptr == req.ctx || nullptr == req.map_keys) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  km_record *record = find_live_km(req.key);
  if (nullptr == record) {
    // Absent keys are a normal read outcome, same as HMGET returning NIL elements.
    if (nullptr != req.version) {
      *req.version = 0;
    }
    return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  }

  if (nullptr != req.version) {
    *req.version = record->version;
  }

  for (size_t i = 0; i < req.map_key_count; ++i) {
    auto iter = record->entries.find(std::string{req.map_keys[i]});
    if (iter == record->entries.end()) {
      continue;
    }
    db_key_map_message_result_t output;
    int32_t res =
        make_km_entry(*req.ctx, gsl::string_view{iter->second.type_name}, gsl::string_view{iter->second.data}, output);
    if (res < 0) {
      return res;
    }
    req.km_output->push_back(std::move(output));
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_km_replace_by_map_keys(const rpc::db::hash_table::unit_test_request &req) {
  if (req.map_entries.empty()) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  km_record *existing = find_live_km(req.key);
  uint64_t current_version = nullptr == existing ? 0 : existing->version;
  // kCompareAndSetHashTable accepts a missing record, a matching version, or an expected version of 0.
  if (nullptr != req.version && current_version != 0 && *req.version != 0 && *req.version != current_version) {
    *req.version = current_version;
    return PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION;
  }

  km_record &record = km_records_[std::string{req.key}];
  for (const auto &entry : req.map_entries) {
    if (nullptr == entry.store) {
      return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
    }
    std::string data;
    if (!entry.store->SerializeToString(&data)) {
      return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
    }
    const absl::string_view store_full_name = entry.store->GetDescriptor()->full_name();
    record.entries[entry.map_key] =
        km_entry{std::string{store_full_name.data(), store_full_name.size()}, std::move(data)};
  }

  if (nullptr != req.version) {
    record.version = current_version + 1;
    *req.version = record.version;
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_km_remove_by_map_keys(const rpc::db::hash_table::unit_test_request &req) {
  if (nullptr == req.map_keys) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  // Plain HDEL: no CAS check and no version bump. The hash keeps its CAS version field, so the key
  // survives until remove_all or TTL expiry even when the last data field is gone.
  km_record *record = find_live_km(req.key);
  if (nullptr == record) {
    return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  }

  for (size_t i = 0; i < req.map_key_count; ++i) {
    record->entries.erase(std::string{req.map_keys[i]});
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_remove_all(const rpc::db::hash_table::unit_test_request &req) {
  erase_key(req.key);
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_set_ttl(const rpc::db::hash_table::unit_test_request &req) {
  clock::time_point expire_at = now() + std::chrono::seconds{req.ttl_second};
  kv_record *kv = find_live_kv(req.key);
  kl_record *kl = find_live_kl(req.key);
  km_record *km = find_live_km(req.key);
  // Production maps EXPIRE's plain integer reply (0 for a missing key) through unpack_nothing, so a
  // missing key is a successful no-op here (same as on_remove_ttl mirroring PERSIST).
  if (nullptr != kv) {
    kv->has_expire = true;
    kv->expire_at = expire_at;
  }
  if (nullptr != kl) {
    kl->has_expire = true;
    kl->expire_at = expire_at;
  }
  if (nullptr != km) {
    km->has_expire = true;
    km->expire_at = expire_at;
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t mock_db::on_remove_ttl(const rpc::db::hash_table::unit_test_request &req) {
  kv_record *kv = find_live_kv(req.key);
  if (nullptr != kv) {
    kv->has_expire = false;
  }
  kl_record *kl = find_live_kl(req.key);
  if (nullptr != kl) {
    kl->has_expire = false;
  }
  km_record *km = find_live_km(req.key);
  if (nullptr != km) {
    km->has_expire = false;
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

}  // namespace testing
}  // namespace atframework
