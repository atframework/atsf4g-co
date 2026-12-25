---
title: 新增服务
---

# 新增服务

## 快速上手：复制标准服务

使用 `src/authsvr/` 作为小型 CS RPC 服务模板；SS RPC 与独立 SDK 可参照
`src/lobbysvr/protocol/CMakeLists.txt`。复制现有声明即可，不需要编写生成模板。
`echosvr` 是原始消息回显示例，不包含完整的业务 RPC 装配。

1. 将 `src/authsvr/` 复制为 `src/examplesvr/`，保留 `protocol/`、`service/app/` 和业务目录结构。
   替换服务名、main 文件名、配置 message/头文件、配置目标名和导出宏；不要复制
   `*.atfw.gen.*` 和原服务的业务 action。
2. 在公共 `com.protocol.proto` 定义新的 `ExamplesvrClientService` 及其消息，
   按[RPC 上手](add-rpc-task)填写方法声明。在新目录的已有生成声明中，将
   `AuthsvrClientService` 改为 `ExamplesvrClientService`。
3. 在复制的 main 中更新配置段与环境变量前缀，以及
   `register_handles_for_examplesvrclientservice()` 和对应生成头文件。
   保留原有公共模块/dispatcher 初始化流程。新增业务模块时在其后挂载。
4. 在 `src/CMakeLists.txt` 加入 `add_subdirectory(examplesvr)`；重新配置/构建，
   填充生成的 action，再次构建。
5. 复制 `install/cloud-native/charts/authsvr/` 为新服务 chart，替换名称和配置段。
   在新 chart 的 `values.yaml` 中分配唯一的 `type_id`，填写对应的 `proc_name` 和 `type_name`。
   需要按类型发现服务时，在 `src/server_frame/protocol/private/protocol/config/svr.hpa.config.proto`
   中添加与 `type_name` 一致的发现别名。在所用 values 的
   `non_cloud_native/deploy.yaml` 登记实例。
6. 按[运行与部署](../getting-started/run-deploy)生成配置并启动新实例，检查发现注册和一次正常 RPC。

为服务和配置分配唯一名称，并保持 values、发现别名和进程布局一致。

## 快速上手：新增 SS RPC 服务声明

已有标准服务要增加一组独立 SS RPC 时，沿用其协议目标，把 service 名和输出位置填入已有 helper。
以大厅服为例，协议文件追加到 `lobbysvr-protocol` 的 `PROTOCOLS`，生成声明为：

```cmake
generate_for_pb_add_ss_service(
  "${PROJECT_NAMESPACE}.ExampleService"
  "${LOBBYSVR_ROOT_DIR}/service"
  TASK_PATH_PREFIX "logic"
  HANDLE_PATH_PREFIX "app"
  PROJECT_NAMESPACE "${PROJECT_NAMESPACE_ID}"
  RPC_ROOT_DIR "${LOBBYSVR_ROOT_DIR}/sdk"
  RPC_DLLEXPORT_DECL LOBBY_RPC_API
  EXTERNAL_SERVICE_PROTOCOLS "lobbysvr-protocol"
  INCLUDE_HEADERS "protocol/pbdesc/example_service.pb.h")
```

在服务和 SDK 已有声明的 `GENERATED_FLOW_NAMES` 中加入同一个 service 全名，
在 main 注册生成的 `register_handles_for_exampleservice()`。
之后给此 service 增加方法只需修改 proto 和业务 action。
独立 SDK 的头文件/源文件清单沿用已有 SDK 声明补充新接口文件。

## 交易行服务组

`src/tradesvr/` 下的 index、matchmaking、order、price、search 进程分别使用 `protocol/<role>/`
中的 SS RPC 和配置协议。`sdk::trade-sdk-<role>` 提供 `rpc::trade_<role>` 下生成的客户端 API。
各 SDK 在 `src/tradesvr/sdk/` 对应子目录的 `CMakeLists.txt` 中独立声明。
各角色 SDK 链接自己的 RPC 协议，并依赖 `sdk::trade-common-sdk`。公共 SDK 链接公共交易协议，
算法位于 `src/tradesvr/sdk/common/trade/`。
各进程直接链接的 SDK 见 `src/tradesvr/service/CMakeLists.txt`。
各进程在自己的 `service/<role>/app/trade_<role>_main.cpp` 中定义 `main_module`。
该模块负责注册服务端 handler，也是该进程的生命周期扩展点。
业务 action 位于各自的 `service/<role>/logic/action/`。单向 RPC 不返回响应。

`tradesvr-price` 按 `logic.trade.available_area_code`、结算池和商品 ID 分片。同一商品在同一池内的
各市场共用基准价。价格服通过一致性哈希选择就绪节点，`TradePriceService.update_standard_price`
也路由到这个节点。`tradesvr_price.max_concurrent_products` 限制定时任务并发数，默认 100。
价格服和订单服的 `global_standard_price_calculate_cycle_start_time_point` 要设置为相同的 UTC 起始秒，
默认 `1692979200`。周期长度取 `ExcelTradeStandardPrice.update_interval` 的整秒数。
起始秒必须为正，周期长度须在 1 到 2147483647 秒之间，否则价格服拒绝结算。

价格服用上一周期的成交更新本期基准价。仅 `is_calculate_standard_price` 为真的市场贡献同质化卖单或拍卖单成交。
自动调价时，`ExcelTradeCommodity.trade_amount_coefficient` 指定系数组，价格服按总成交数量选取
不超过该数量的最高档。价格服汇总各分片上报的成交额和成交量，再相除得到整数均价。
单个周期内的跨分片成交量在 `int64` 范围内，直接累加。写入价格池的成交额最多为 `INT64_MAX`，该上限不影响跨分片均价。
整数均价与上期价格的差额乘以该档百分比，再向零取整并限制涨跌幅。
首次计算使用 `price_def`。无成交或系数为零时沿用原价。两种锁价模式分别沿用原价或使用 `price_locked`。

订单服按成交时间分周期保留统计。`get_product_stat_info.calculate_cycle_idx` 填非零的周期起始秒，
可只读查询当前周期或历史周期，不能同时设置 `need_clear_cache`。周期长度变化后仍可按旧起点读取
尚未回收的成交。订单服收到后续基准价后，清理早于该价格周期起点的统计。价格服按当前周期长度查询，
不会自动把旧周期成交重新分组。没有对应统计时，查询起点须在配置的起始秒与当前周期起点之间（含两端），
并且与当前周期对齐，才能返回空统计。其他起点返回参数错误。
当前周期的统计会随成交变化。只有所有参与分片都返回 `cycle_finished = true`，价格服才会结算。

价格服写入 `table_trade_product_price_pool` 后向各市场订单分片发送 `product_standard_price_sync`。
收集成交期间订单节点集合或版本发生变化时，价格服放弃本轮结果，重试时重新查询。
写库成功后发现路由变化时，价格服停止向旧节点发送通知。重试或重启时，已落库的当前周期只需向当前节点补发通知。

订单服更新缓存、回收已结算的统计，并向主索引同步快照。冷启动默认价的版本为 0，首次落库的版本为 1。
同一周期内，主索引忽略旧版本的订单价格，索引副本忽略旧版汇总携带的价格。同版本补发和单独的价格同步仍可修正价格。
副本拉取历史价格失败时保留旧快照，成功收到空快照时清空历史。切换结算池后，副本丢弃旧池的回包。
主索引在拉取历史期间或刚接管主槽时收到结算通知，会在限频间隔过后的下一次刷新中重新读库。
并发拉取时，后发请求成功更新缓存后，先发请求的回包不能再覆盖它。后发请求失败时，先发请求的有效结果仍可写入。

订单分片归属变化后，主索引会重新拉取最新周期的所有订单分片，即使之前已收到部分数据。
切换前发出的拉取请求如果在切换后才收到回包，主索引会丢弃该回包。
拉取商品分布期间，如果商品切换结算池或被移除，主索引和副本都会丢弃该次拉取的回包。

查询历史价格时，索引服返回查询时刻最近已生效的价格。早于最早保留周期时返回空。
时间戳为 0 或不早于最新周期时返回全部保留记录。同一周期有多条记录时，以最高版本为准。

热销排序优先使用最新历史周期的成交量。同周期成交量修正后，索引服刷新排序。
拉取失败时保留原值，确认历史为空时改用当前周期的成交量。

搜索服合并热销缓存时，取所有仍有下一页的分组中排名最靠前的页尾作为边界。
请求越过该边界时，需要先检查该组的后续商品，以免漏掉销量更高的商品。缓存有效期不变。
撮合服在服务发现全量重建后重新检查商品归属，原主节点释放已移交商品的预购定时器。

订单服处理 `fetch_sales_order` 和 `fetch_purchase_order` 时，若部分分片未就绪，
会在 `result_code` 中返回 `EN_ERR_TRADE_ORDER_SERVICE_NOT_READY`，同时保留已就绪分片的订单。
`has_more_data` 仍表示已查询分片是否还有下一页。撮合服将这一批查询标记为不完整，继续查询其他节点并撮合可用订单。
不完整的空页不会写入无卖单缓存。快速购买保留每笔已完成的事务结果，未匹配的请求返回未就绪错误。
预购不会将不完整的分页游标转发给副本，下一轮从头查询。

客户端通过 `LobbysvrClientService` 的 `trade_auction_order_publish` 挂单，通过
`trade_bid_order_publish` 竞价或一口价购买。卖家可用 `trade_order_cancel` 撤销尚无人出价的订单。
`trade_auction_fetch_order_info`、`trade_auction_index` 和 `trade_auction_recommend_order_ticket`
分别用于拉取详情、分类搜索和推荐。

竞价和预购从玩家的虚拟仓库扣款，领取货币时可以省略目标位置。普通道具需要接入方注册
格子容器并提供道具的格子配置。挂单时指定来源格子和数量，领取成交或撤单退回的道具时
用 `target_position` 指定接收方的格子。示例大厅默认只初始化虚拟仓库。

在 `resource/ExcelTables/TradeMarket.xlsx` 的 `Commodity` 表中，用 `item_id` 关联
`Item.xlsx` 的 `type_id`。挂单和商品索引用 `ItemAlgorithmTypeOption::GetItemType(item_id)`
返回的 `item_type` 作为大类，从道具表读取 `minor_type` 和 `rarity`。

订单推荐在 `DTradeRecommendOrderTicketRule.trade_market_id` 中指定市场，无需在每条筛选规则中重复填写。
搜索服按市场和价格模式分别缓存推荐结果。订单服为拍品维护当前价索引（`CURRENT`，默认）。
有正数一口价的拍品还会进入一口价索引（`FIXED`）。抬价只更新当前价索引和相关视图。
推荐查询暂不支持 `MIXED`。任何一条规则或游标指定该模式，整个请求返回 `EN_ERR_INVALID_PARAM`。

评分推荐按 `price_mode` 选择索引，价格范围和排序使用同一种价格。
推荐分和稀有度依次降序，相同时按所选价格升序，最后按订单号升序。

翻页时，保持查询模式不变，将上一页末单的推荐分、稀有度、订单号和 `recommend_price_mode`
填入 `bound_exclude` 对应字段，`price` 填该模式下的价格。例如末单当前价为 110、一口价为 200，
`CURRENT` 查询传 `CURRENT` 和 110，`FIXED` 查询传 `FIXED` 和 200。
两端都从严格大于游标的位置继续。传入错误的排序键可能导致重复或漏单。

拍卖搜索使用 `search_rule`，评分推荐使用 `batch_recommend_score_rule[].rule.filter_rule`。
两者的 `major_index_type` 都使用 `EnItemType`，填 0 表示不限大类。`min_rarity` 和 `max_rarity`
包含边界，填 0 表示该侧不限。例如，只筛选稀有度 20 时，将两者都设为 20，省略大类。
不限最高价时将 `max_price` 设为 `-1`。

商品标签的推荐分由 `calculate_recommend_score` 计算，默认返回 `1`。挂单时传入商品键和
道具实例，索引服生成标签时只提供商品键。只有正分订单参与评分推荐。

大厅发布同质化卖单和拍卖卖单时，与索引服共用 `initialize_product_label_and_custom_index`。
业务需要额外分类时，在该函数中按索引类型填入一个或多个值。大厅将这些值写入
`DTradeOrderTicketDetail.custom_index_type`，搜索和推荐使用相同的类型和值。示例商品不预设自定义索引。

每个进程在 `install/cloud-native/charts/tradesvr-<role>/` 下有独立 chart。默认本地部署的第 9 组
配置各角色的实例。类型 ID 跟随 `svr.hpa.config.proto` 中 `logic_discovery_selector_cfg`
的字段编号。order、matchmaking、index、search、price 分别使用 51、52、53、54、55。

交易配置位于 `install/cloud-native/values/default/modules/trade.yaml`。启用交易模块的 chart 将
`trade.logic` 渲染为 `logic.trade`，由 `logic_trade_cfg` 读取。
`trade.service.<role>` 提供角色配置，`trade.service.common` 写入各角色的 `shared_setting`。
`trade.hpa.<role>` 提供各角色的 HPA 参数。进程读取渲染后的 `tradesvr_<role>` 配置段，
环境变量前缀为 `ATAPP_TRADESVR_<ROLE>`。

order 的自定义规则配置在 `trade.hpa.order.rule.custom`。
`tgf_hpa_rule_search_cpu_rate` 保留扩容阈值 300 和缩容阈值 250，需要监控后端提供对应时间序列。
`product_sales_order` 定义订单数的分组聚合，样本采集需接入订单业务实现。

## 定制与详细设计

服务端公共装配见 `src/server_frame/logic/logic_server_setup.h`；
生成规则见[RPC 与代码生成](../architecture/rpc-codegen)。
服务实现会由 helper 组织为可执行文件与 private 静态库，入口目录默认 `app/`。
测试应使用工程测试 helper；涉及服务端 RPC 的测试见[RPC 单元测试](rpc-unit-test)。

需要自定义编译、生成或部署方式时，再阅读 `src/service-functions.cmake`、
`src/tools/generate_for_pb_utility.cmake` 和 `install/cloud-native/charts/libapp/`。
