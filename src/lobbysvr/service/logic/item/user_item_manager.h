// Copyright 2026 atframework

#pragma once

#include <design_pattern/noncopyable.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/common/com.struct.item.common.pb.h>
#include <protocol/pbdesc/com.const.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <cli/cmd_option_list.h>
#include <data/user_type_define.h>
#include <gsl/select-gsl.h>
#include <logic/item/user_item_operation_handler.h>
#include <memory/rc_ptr.h>
#include <rpc/rpc_utils.h>

#include <memory>
#include <unordered_map>
#include <utility>

namespace PROJECT_NAMESPACE_ID {
class SCUserGMCommandRsp;
}  // namespace PROJECT_NAMESPACE_ID

namespace rpc {
class context;
}
class user;

namespace item_algorithm = ITEM_ALGORITHM_NAMESPACE_ID::item_algorithm;

class user_item_manager : public atfw::util::design_pattern::noncopyable {
  friend struct item_operation_checked_add_request;
  friend struct item_operation_checked_sub_request;

 public:
  explicit user_item_manager(user& owner);
  user& get_owner() { return *owner_; }
  const user& get_owner() const { return *owner_; }

  static void register_item_type_handler(gsl::span<const PROJECT_NAMESPACE_ID::EnItemType> item_type,
                                         atfw::util::memory::strong_rc_ptr<item_operation_handler> handler);

 public:
  item_operation_checked_add_request check_add(
      rpc::context&, google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance>&&,
      const item_algorithm::ItemOperationSource& source) const;
  item_operation_checked_sub_request check_sub(rpc::context&,
                                               google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic>&&,
                                               const item_algorithm::ItemOperationSource& source) const;
  // 只支持虚拟仓库道具
  item_operation_checked_sub_request check_sub(
      rpc::context&, const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemOffset>&,
      const item_algorithm::ItemOperationSource& source, int32_t multiple = 1) const;
  // 构造带预设失败码的扣减请求：调用方前置校验不通过时，直接把错误透出给上层
  static item_operation_checked_sub_request make_check_sub_failed(user& owner, int32_t error_code,
                                                                 int32_t failed_type_id = 0);
  item_operation_result check_has(rpc::context&,
                                  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic>&&);
  int32_t on_item_not_enough(rpc::context&, int32_t type_id);
  // 小于0为错误码
  int64_t get_count(rpc::context&, int32_t type_id);

 public:
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type generate_item_from_offset_cfg(
      rpc::context&, const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemOffset>& offset_cfg,
      google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance>& out_instances,
      int32_t multiple = 1) const;

  // Return False 时数据不可用 不要读取
  bool find_position(rpc::context&, google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance>& input);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::rpc_result<int64_t> generate_item_guid(rpc::context& ctx) const;

  static bool check_offset_instance_match(
      const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemOffset>& offset_cfg,
      const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance>& instances, int32_t multiple = 1);

  // GM: add_item <type_id> <count> [<type_id> <count> ...]，按 type_id count 成对读取
  static void on_gm_cmd_add_item(const std::shared_ptr<rpc::context>& ctx, const user_ptr_t& user_inst,
                                 const std::shared_ptr<PROJECT_NAMESPACE_ID::SCUserGMCommandRsp>& rsp,
                                 ::util::cli::cmd_option_list& params);

 private:
  user* ATFW_UTIL_MACRO_NONNULL owner_;

  static std::unordered_map<PROJECT_NAMESPACE_ID::EnItemType, int32_t> item_type_handler_id_;
  static std::unordered_map<int32_t, atfw::util::memory::strong_rc_ptr<item_operation_handler>> item_type_handler_;
};
