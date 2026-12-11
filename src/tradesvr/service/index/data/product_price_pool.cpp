// Copyright 2026 atframework
// Create by owent on 2026-12-09

#include "data/product_price_pool.h"

#include <log/log_wrapper.h>

#include <utility/protobuf_mini_dumper.h>

#include <utility>
#include <vector>

#include "data/product_distribution.h"

namespace {
constexpr static const size_t kPricePoolKeepHistoryCount = 3;
}

void product_price_pool_access::bind(product_distribution& pd,
                                     const atfw::util::memory::strong_rc_ptr<product_price_pool>& ppp) {
  bool trigger_pd_event = false;
  do {
    if (pd.slot_set_.price_pool == ppp) {
      break;
    }
    trigger_pd_event = true;

    // 解绑老价格索引
    if (pd.slot_set_.price_pool) {
      pd.slot_set_.price_pool->refer_products_.erase(&pd);
    }

    // 绑定新价格索引
    pd.slot_set_.price_pool = ppp;
  } while (false);

  // 价格索引引用
  if (ppp) {
    ppp->refer_products_[&pd] = pd.shared_from_this();
  }

  if (trigger_pd_event) {
    pd.on_price_pool_changed();
  }
}

void product_price_pool_access::unbind(product_distribution& pd) { bind(pd, nullptr); }

void product_price_pool_access::notify_price_pool_changed(product_distribution& pd) { pd.on_price_pool_changed(); }

product_price_pool::product_price_pool(atfw::trade::DTradeStandardPriceKey product_price_key)
    : price_pool_key_(std::move(product_price_key)) {
  FWLOGINFO("price pool({}:{}:{})@{} created", price_pool_key_.area_code(), price_pool_key_.price_pool_id(),
            price_pool_key_.trade_product_id(), reinterpret_cast<const void*>(this));
}

product_price_pool::~product_price_pool() {
  if (data_.empty()) {
    FWLOGINFO("price pool({}:{}:{})@{} destroy(NO DATA)", price_pool_key_.area_code(), price_pool_key_.price_pool_id(),
              price_pool_key_.trade_product_id(), reinterpret_cast<const void*>(this));
  } else {
    FWLOGINFO("price pool({}:{}:{})@{} destroy(cycle id: {})", price_pool_key_.area_code(),
              price_pool_key_.price_pool_id(), price_pool_key_.trade_product_id(), reinterpret_cast<const void*>(this),
              (*data_.rbegin()).timestamp().seconds());
  }
}

bool product_price_pool::merge(const atfw::trade::trade_product_standard_price_info& input) {
  if (input.timestamp().seconds() <= 0) {
    return false;
  }

  if (data_.empty()) {
    FWLOGINFO("price pool({}:{}:{})@{} update cycle id {}", price_pool_key_.area_code(),
              price_pool_key_.price_pool_id(), price_pool_key_.trade_product_id(), reinterpret_cast<const void*>(this),
              input.timestamp().seconds());
    FWLOGDEBUG("price pool({}:{}:{})@{} update data:\n\t{}", price_pool_key_.area_code(),
               price_pool_key_.price_pool_id(), price_pool_key_.trade_product_id(), reinterpret_cast<const void*>(this),
               input.ShortDebugString());
    data_.emplace_back(input);

    // 通知商品变更推荐分和索引
    notify_data_changes();
    return true;
  }

  const auto timestamp = protobuf_to_system_clock(input.timestamp());
  auto iter = data_.begin();
  // 历史已满时忽略早于最老周期的数据。
  if (data_.size() >= kPricePoolKeepHistoryCount && protobuf_to_system_clock(iter->timestamp()) > timestamp) {
    return false;
  }
  while (iter != data_.end() && protobuf_to_system_clock(iter->timestamp()) < timestamp) {
    ++iter;
  }

  const bool same_timestamp = iter != data_.end() && protobuf_to_system_clock(iter->timestamp()) == timestamp;
  if (same_timestamp && iter->max_price() == input.max_price() && iter->min_price() == input.min_price() &&
      iter->standard_price() == input.standard_price() && iter->total_count() == input.total_count() &&
      iter->total_price() == input.total_price() && iter->next_calculate_ts() == input.next_calculate_ts()) {
    return false;
  }

  FWLOGINFO("price pool({}:{}:{})@{} update cycle id {}", price_pool_key_.area_code(), price_pool_key_.price_pool_id(),
            price_pool_key_.trade_product_id(), reinterpret_cast<const void*>(this), input.timestamp().seconds());
  FWLOGDEBUG("price pool({}:{}:{})@{} update data:\n\t{}", price_pool_key_.area_code(), price_pool_key_.price_pool_id(),
             price_pool_key_.trade_product_id(), reinterpret_cast<const void*>(this), input.ShortDebugString());

  if (same_timestamp) {
    *iter = input;
  } else {
    data_.insert(iter, input);
  }

  while (data_.size() > kPricePoolKeepHistoryCount) {
    data_.pop_front();
  }

  // 同周期的基准价格修正也会影响推荐分。
  notify_data_changes();
  return true;
}

bool product_price_pool::is_cycle_ready(int64_t cycle_id) const noexcept {
  for (auto iter = data_.rbegin(); iter != data_.rend(); ++iter) {
    if (iter->timestamp().seconds() == cycle_id) {
      return true;
    }
  }

  return false;
}

int64_t product_price_pool::get_latest_cycle_id() const noexcept {
  if (data_.empty()) {
    return 0;
  }

  return (*data_.rbegin()).timestamp().seconds();
}

const atfw::trade::trade_product_standard_price_info* product_price_pool::get_standard_price_info(
    int64_t cycle_id) const noexcept {
  for (auto iter = data_.rbegin(); iter != data_.rend(); ++iter) {
    if (0 == cycle_id || iter->timestamp().seconds() == cycle_id) {
      return &(*iter);
    }
  }

  return nullptr;
}

void product_price_pool::notify_data_changes() {
  std::vector<atfw::util::memory::strong_rc_ptr<product_distribution>> products;
  products.reserve(refer_products_.size());

  for (auto& pd : refer_products_) {
    products.emplace_back(pd.second.lock());
  }

  // 先解绑
  for (auto& pd : products) {
    if (!pd) {
      continue;
    }

    product_price_pool_access::notify_price_pool_changed(*pd);
  }
}
