# Trade marketplace

Use this guide for `tradesvr` order matching, search, indexing, and pricing. Player matchmaking belongs to `matchsvr`.
The C++ paths below are relative to `src/tradesvr/service/`. Follow shared calls into `src/tradesvr/sdk/`.
Check the market and pool settings in the trade section of `doc/docs/development/add-service.md`.

- For search pagination, follow `search/logic/global_search_cache_manager.cpp` into the index query.
  Compare cold and cached results with different group rankings and partially loaded pages.
- For pricing, trace the requested cycle from `price/logic/global_price_manager.cpp` through
  `order/logic/global_order_manager.cpp` and back to the stored price and order notification.
  Check a shard handoff during collection and during the write. Verify that replay sends the stored result once.
- Check order price versions in `index/data/product_price_pool.cpp` and replica summary versions in
  `index/data/product_distribution.cpp`. Exercise late and price-only updates.
- For preorder matching, inspect `matchmaking/logic/global_matchmaking_manager.cpp`. Check timer ownership after
  discovery rebuilds. In `matchmaking/data/order_batch.cpp`, test mixed shard readiness on one node and across nodes.
  Keep ready orders eligible. Only a complete empty page may populate the no-sales cache for the buyer budget.

Use the RPC fixtures under `src/tradesvr/test/` and `src/tradesvr/service/matchmaking/test/`.
Select the relevant trade targets with the testing and RPC unit test skills.
