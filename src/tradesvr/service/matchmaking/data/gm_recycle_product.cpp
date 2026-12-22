// Copyright 2026 atframework

#include "data/gm_recycle_product.h"

#include <config/logic_config.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/rpc_context.h>
#include <rpc/rpc_shared_message.h>

namespace trade_matchmaking {
namespace {
constexpr int32_t kClose = 0;
constexpr int32_t kOpen = 1;
constexpr int64_t kHistorySeconds = 15 * 24 * 60 * 60;
namespace recycle_db = rpc::db::table_trade_matchmaking_recycle;
}  // namespace

rpc::result_code_type gm_recycle_product::db_load(rpc::context& ctx) {
  if (loaded_) {
    RPC_RETURN_CODE(0);
  }
  auto record = rpc::make_shared_message<PROJECT_NAMESPACE_ID::table_trade_matchmaking_recycle>(ctx);
  uint64_t version = 0;
  const auto result = RPC_AWAIT_CODE_RESULT(
      recycle_db::get_all(ctx, logic_config::me()->get_deployment_environment_name(), key_.area_code(),
                          key_.trade_market_id(), key_.trade_product_id(), *record, version));
  if (result < 0 && result != PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND &&
      result != PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND) {
    RPC_RETURN_CODE(result);
  }
  // 按时间戳同步排期，保留仍存在的指令对象。记录不存在时所有本地指令均已失效。
  const auto& entries = record->product_recycle().recycle_time_info();
  if (result == 0) {
    for (const auto& entry : entries) {
      schedule_[entry.first] = entry.second;
    }
  }
  for (auto iter = schedule_.begin(); iter != schedule_.end();) {
    if (result != 0 || entries.find(iter->first) == entries.end()) {
      iter = schedule_.erase(iter);
    } else {
      ++iter;
    }
  }
  invalidated_before_ = 0;
  version_ = result == 0 ? version : 0;
  save_error_ = 0;
  loaded_ = true;
  RPC_RETURN_CODE(0);
}

rpc::result_code_type gm_recycle_product::db_save(rpc::context& ctx) {
  if (save_error_ < 0) {
    RPC_RETURN_CODE(save_error_);
  }
  rpc::shared_message<PROJECT_NAMESPACE_ID::table_trade_matchmaking_recycle> record{ctx};
  const auto environment = logic_config::me()->get_deployment_environment_name();
  record->set_deployment_environment(environment.data(), environment.size());
  record->set_area_code(key_.area_code());
  record->set_market_id(key_.trade_market_id());
  record->set_product_id(key_.trade_product_id());
  auto& data = *record->mutable_product_recycle()->mutable_recycle_time_info();
  for (const auto& entry : schedule_) {
    data[entry.first] = entry.second;
  }
  int32_t result = 0;
  if (version_ == 0) {
    result = RPC_AWAIT_CODE_RESULT(recycle_db::insert(ctx, record, &version_));
  } else {
    result = RPC_AWAIT_CODE_RESULT(recycle_db::replace(ctx, record, version_));
  }
  if (result < 0) {
    // CAS 冲突或写入结果未知，保留节点供重读时复用，重读成功前禁止使用旧额度。
    loaded_ = false;
    save_error_ = result;
    FCTXLOGERROR(ctx, "Save recycle product {}:{}:{} failed with {}", key_.area_code(), key_.trade_market_id(),
                 key_.trade_product_id(), result);
  }
  RPC_RETURN_CODE(result);
}

int32_t gm_recycle_product::process_gm_cmd(const request_type& request, int64_t now) {
  if (save_error_ < 0) {
    return save_error_;
  }
  const int64_t timestamp = request.recycle_date() == 0 ? now : request.recycle_date();
  const auto type = request.on_off_switch();
  if (timestamp <= 0 || (type != kClose && type != kOpen) ||
      (type == kOpen && (request.count() <= 0 || request.min_price() < 0 || request.max_price() < 0 ||
                         (request.max_price() > 0 && request.min_price() > request.max_price())))) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  auto previous = schedule_.lower_bound(timestamp);
  const bool exists = previous != schedule_.end() && previous->first == timestamp;
  if (exists && previous->second.type() != type) {
    // 相同时间的反向指令撤销原有指令。
    schedule_.erase(previous);
  } else {
    if (!exists) {
      previous = schedule_.emplace_hint(previous, timestamp, time_info{});
    }
    auto& info = previous->second;
    info.set_valid(true);
    info.set_type(type);
    info.set_recycle_date(timestamp);
    info.set_src_zero(request.recycle_date() == 0);
    info.set_min_price(type == kOpen ? request.min_price() : 0);
    info.set_max_price(type == kOpen ? request.max_price() : 0);
    info.set_left_count(type == kOpen ? request.count() : 0);
    if (timestamp < invalidated_before_) {
      invalidated_before_ = timestamp;
    }
  }
  get_running(now);
  while (!schedule_.empty() && !schedule_.begin()->second.valid() && now - schedule_.begin()->first > kHistorySeconds) {
    schedule_.erase(schedule_.begin());
  }
  return 0;
}

gm_recycle_product::time_info* gm_recycle_product::get_running(int64_t now) {
  if (save_error_ < 0 || now <= 0) {
    return nullptr;
  }
  auto active = schedule_.upper_bound(now);
  if (active == schedule_.begin()) {
    return nullptr;
  }
  --active;
  // 每笔回收都会查询生效指令，只处理自上次查询以来新失效的区间。
  if (active->first > invalidated_before_) {
    for (auto iter = schedule_.lower_bound(invalidated_before_); iter != active; ++iter) {
      iter->second.set_valid(false);
    }
    invalidated_before_ = active->first;
  }
  auto& info = active->second;
  return info.valid() && info.type() == kOpen && info.left_count() > 0 ? &info : nullptr;
}

int64_t gm_recycle_product::next_running_time(int64_t now) const {
  if (save_error_ < 0 || now < 0) {
    return 0;
  }
  auto next = schedule_.upper_bound(now);
  return next == schedule_.end() ? 0 : next->first;
}
}  // namespace trade_matchmaking
