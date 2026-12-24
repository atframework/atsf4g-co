---
title: Adding a Service
---

# Adding a Service

## Quick Start: Copy a Standard Service

Use `src/authsvr/` as a small CS RPC service template. For SS RPCs and a separate SDK, follow
`src/lobbysvr/protocol/CMakeLists.txt`. Copy declarations without writing generation templates.
`echosvr` demonstrates raw message echoing and does not include full business RPC setup.

1. Copy `src/authsvr/` to `src/examplesvr/`, keeping `protocol/`, `service/app/`, and business directories.
   Rename the service, main file, config message/header, config target, and export macro. Do not copy
   `*.atfw.gen.*` or the original service's business actions.
2. Declare `ExamplesvrClientService` and its messages in the shared `com.protocol.proto`,
   following the [RPC quick start](add-rpc-task). Change `AuthsvrClientService` to
   `ExamplesvrClientService` in the copied generation declaration.
3. Update the copied main's config section, environment prefix, generated header, and
   `register_handles_for_examplesvrclientservice()`. Keep its shared module/dispatcher initialization
   flow; attach new business modules afterward.
4. Add `add_subdirectory(examplesvr)` to `src/CMakeLists.txt`, reconfigure/build, implement the generated
   actions, and build again.
5. Copy `install/cloud-native/charts/authsvr/` for the new chart and rename its service/config section.
   Assign a unique `type_id` and set the corresponding `proc_name` and `type_name` in the new chart's `values.yaml`.
   If the service requires discovery by type, add an alias matching `type_name` in
   `src/server_frame/protocol/private/protocol/config/svr.hpa.config.proto`.
   Add instances to the active values' `non_cloud_native/deploy.yaml`.
6. [Generate configuration and start](../getting-started/run-deploy) the instance; check discovery registration and one normal RPC.

Use distinct service and config names. Keep values, discovery aliases, and process layout consistent.

## Quick Start: Declare a New SS RPC Service

For a new SS RPC group in an existing standard service, reuse its protocol target and fill the service name and
output locations in the existing helper. For the lobby, append the proto to `lobbysvr-protocol`'s
`PROTOCOLS` and declare:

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

Add the same service full name to the service and SDK's existing `GENERATED_FLOW_NAMES`, and register
`register_handles_for_exampleservice()` in main. Subsequent methods need only proto and business action edits.
Extend the existing SDK header/source lists for the new API files.

## Trade Service Group

The index, matchmaking, order, price, and search processes under `src/tradesvr/` each use the SS RPC and config
schemas in `protocol/<role>/`. The `sdk::trade-sdk-<role>` target exposes the generated client API in `rpc::trade_<role>`.
Each SDK is declared in the `CMakeLists.txt` of its own subdirectory under `src/tradesvr/sdk/`.
Each role SDK links its RPC protocol and depends on `sdk::trade-common-sdk`. The common SDK links the shared trade
protocol, and its algorithms live under `src/tradesvr/sdk/common/trade/`.
The direct SDK dependencies for each process are declared in `src/tradesvr/service/CMakeLists.txt`.
Each process defines its own `main_module` in `service/<role>/app/trade_<role>_main.cpp` for handler registration
and process-specific lifecycle hooks. Add business logic in the role's `service/<role>/logic/action/` directory.
One-way RPCs return no response.

`tradesvr-price` shards by area from `logic.trade.available_area_code`, calculation pool, and product ID.
Markets in the same pool share a standard price for each product. Consistent hashing selects a ready price node
for both scheduled settlement and `TradePriceService.update_standard_price`. The default limit for concurrent
scheduled tasks is 100 products (`tradesvr_price.max_concurrent_products`). Set
`global_standard_price_calculate_cycle_start_time_point` to the same UTC epoch second on price and order servers.
It defaults to `1692979200`. The cycle length is the whole seconds in `ExcelTradeStandardPrice.update_interval`.
The price server rejects settlement unless the start second is positive and the interval is between 1 and
2,147,483,647 seconds, inclusive.

The price server uses the previous cycle's trades to set the current price. Only markets with `is_calculate_standard_price`
enabled contribute sales or auction trades. For automatic pricing, `ExcelTradeCommodity.trade_amount_coefficient`
selects a group. The highest threshold at or below the total quantity sold determines the percentage.
The total quantity across shards fits in an `int64` for each cycle.
The price server sums the amounts and quantities reported by all shards before dividing
to obtain the integer average. The `INT64_MAX` cap on the stored amount does not affect this average.
The server applies the percentage to the difference between the integer average and the previous price.
The adjustment truncates toward zero
before the increase and decrease limits apply. The initial price is `price_def`. No trades or a zero coefficient
leave the price unchanged. The two lock modes keep the previous price or use `price_locked`.

Order servers group trades by execution time. Set `get_product_stat_info.calculate_cycle_idx` to a nonzero
start second to read the current or a past cycle. Leave `need_clear_cache` off. After an interval change,
the original start second still retrieves retained trades. When an order server receives a later standard price,
it clears statistics from before that price's cycle start. The price server queries the current interval without
regrouping previous trades. If no statistics remain, the requested start must
align with the current interval and fall between the configured start and the current cycle start, inclusive.
Valid requests return empty statistics. Other start times return a parameter error.
Current totals can change. The price server waits for `cycle_finished = true` from every contributing shard
before settling the cycle.

After writing `table_trade_product_price_pool`, the price server sends `product_standard_price_sync` to each
market's order shards. If the order node set or its version changes during collection, the price server discards
the results and queries the shards again on retry. If it detects a routing change after the write, it skips delivery
to the old nodes. On retry or restart, it only resends the stored current price to the current nodes.

Order servers refresh their cache, release settled statistics, and send snapshots to the primary index.
The initial configured price has version 0. The first stored price has version 1. Within a cycle, the primary
index ignores older price versions from order shards. Replicas ignore prices in older summaries but still accept
same-version corrections and price-only updates. Replicas keep their previous price history if a pull fails.
A successful empty snapshot clears the history. After a pool change, replicas discard replies from the previous pool.
If a settlement arrives during a history read or just after a replica takes over, the primary reads the database
again on the next refresh after the pull interval. Once a later request updates the cache, an earlier reply cannot
overwrite it. If the later request fails, the earlier request can still update the cache.

When order shards change owners, the primary index reloads all shards for the latest cycle, even if it has
already received some of the data. It discards replies to requests sent before the change.
If a product changes settlement pools or is removed during a distribution fetch, both the primary index and
its replicas discard the reply.

For historical prices, the index returns the last price in effect at the requested time. A timestamp before the
earliest retained cycle returns no price. A zero timestamp or one at or after the latest cycle returns all retained
records. If a cycle has multiple records, the highest version wins.

The index ranks bestsellers by sales volume in the latest historical cycle. It updates the ranking when the
volume for that cycle changes. A failed pull preserves the previous volume. A confirmed empty history makes
the index use the current cycle's volume.

When merging cached bestseller pages, the search server uses the highest-ranked last item among groups with more
pages as the boundary. Requests beyond it may need more items from that group to preserve the sales ranking.
Cache lifetimes stay the same. After a full service discovery rebuild, the matching server checks ownership again
and releases preorder timers for products that moved to other nodes.

When some shards are still loading, `fetch_sales_order` and `fetch_purchase_order` return
`EN_ERR_TRADE_ORDER_SERVICE_NOT_READY` in `result_code` along with orders from ready shards.
`has_more_data` still indicates whether the queried shards have another page. The matching server marks the result
as incomplete, queries the remaining nodes, and matches available orders. It never caches an incomplete empty page
as evidence that no sales are available. Quick purchases keep completed transaction results and report the readiness
error for unmatched requests. Preorder matching skips forwarding incomplete cursors to replicas and starts from
the beginning on the next round.

Clients list auctions through `LobbysvrClientService` using `trade_auction_order_publish` and bid or buy out an
auction using `trade_bid_order_publish`. Sellers can use `trade_order_cancel` before anyone bids.
Use `trade_auction_fetch_order_info` for details, `trade_auction_index` for category searches, and
`trade_auction_recommend_order_ticket` for recommendations.

Bids and purchase orders debit the player's virtual inventory. Clients can omit the target position when
claiming currency. For ordinary items, register a grid container and provide the item's grid configuration.
Specify the source cell and quantity when listing an item. Set `target_position` to the recipient's cell when
claiming a purchase or a returned item. The sample lobby initializes only the virtual inventory by default.

In the `Commodity` sheet of `resource/ExcelTables/TradeMarket.xlsx`, map `item_id` to `type_id` in `Item.xlsx`.
Listings and the product index use the `item_type` returned by `ItemAlgorithmTypeOption::GetItemType(item_id)`
as the major category. Both read `minor_type` and `rarity` from the item table.

Set the market once in `DTradeRecommendOrderTicketRule.trade_market_id`. Individual filters can omit it.
The search service caches recommendations separately for each market. When a bid raises the current price of an
auction without a buyout price, recommendations filtered by rarity keep only the entry for the new price.

Score-based recommendations use the filter's `price_mode` to check the price range. Auctions rank by descending
score, then descending rarity, then ascending price. Auctions with a buyout use the buyout price (`FIXED`).
Other auctions use the current bid (`CURRENT`). At the same price, `CURRENT` precedes `FIXED`, with ties within
each mode broken by ascending order ID.

For the next page, fill `bound_exclude` with the last order's ranking key. Copy its score, rarity, and order ID.
Set `price_mode` to the order's `recommend_price_mode` and `price` to the corresponding price. For example, if
the current bid is 110 and the buyout price is 200, send `FIXED` and 200 even when filtering by current bid.
Both services resume strictly after the supplied key. They no longer correct the price or mode by order ID.
An incorrect key can repeat or skip orders.

Auction searches use `search_rule`. Score-based recommendations use `batch_recommend_score_rule[].rule.filter_rule`.
For both filters, `major_index_type` takes an `EnItemType` value. Set it to 0 for all categories.
The `min_rarity` and `max_rarity` bounds are inclusive. A zero bound leaves that side open.
To match only rarity 20 across all categories, set both bounds to 20 and omit the category.
Set `max_price` to `-1` for no upper price limit.

The label's recommendation score comes from `calculate_recommend_score`, which returns `1` by default.
The lobby passes the product key and item instance. The index service supplies only the product key.
Only orders with a positive score qualify for score-based recommendations.

The lobby and the index service share `initialize_product_label_and_custom_index` for both homogeneous sales
and auction listings. To add a custom category, populate one or more values per index type in that function.
The lobby stores them in `DTradeOrderTicketDetail.custom_index_type`. Search and recommendation filters use
the same types and values. The sample products define no custom indexes.

Each process has a chart under `install/cloud-native/charts/tradesvr-<role>/`. Group 9 in the default local deployment
defines the instances for each role. The type IDs match the `logic_discovery_selector_cfg` field numbers in
`svr.hpa.config.proto`. Order, matchmaking, index, search, and price use 51, 52, 53, 54, and 55, respectively.

Trade settings live in `install/cloud-native/values/default/modules/trade.yaml`. Charts that enable the trade module
render `trade.logic` as `logic.trade`, which is read as `logic_trade_cfg`. `trade.service.<role>` supplies each
role's settings, and `trade.service.common` is written to each role's `shared_setting`.
`trade.hpa.<role>` holds per-role HPA settings. Each process reads the rendered
`tradesvr_<role>` section and the `ATAPP_TRADESVR_<ROLE>` environment variable prefix.

The order service's custom rules are configured under `trade.hpa.order.rule.custom`.
`tgf_hpa_rule_search_cpu_rate` retains scale-up and scale-down thresholds of 300 and 250 and requires a matching
time series from the monitoring backend. `product_sales_order` defines the grouped order count aggregation,
with sample collection to be added in the order service implementation.

## Customization and Design

Shared service setup is declared in `src/server_frame/logic/logic_server_setup.h`;
see [RPC and code generation](../architecture/rpc-codegen) for generation rules.
Helpers organize service code into an executable and a private static library, with `app/` as the default
entry-point directory. Use project test helpers; see [RPC tests](rpc-unit-test) for service RPC paths.

For custom build, generation, or deployment behavior, read `src/service-functions.cmake`,
`src/tools/generate_for_pb_utility.cmake`, and `install/cloud-native/charts/libapp/`.
