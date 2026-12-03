# Expression e-graph optimizer: stage two

This stage extends the e-graph, cost model and empty ExprSet pass introduced
in stage one with one rewrite: `EqualChainSwitchToIn`. A CASE with at least
eight VARCHAR equality tests against the same input column can become one
`IN` lookup and a shared result template. The rule supports a matching scalar
literal or a single-entry VARCHAR map containing that literal.

The matcher preserves NULL and ELSE behavior, duplicate keys and input
bindings. It requires resolved deterministic functions, compatible call
signatures and an execution-pool factory for the constant lookup array.
Unsupported expressions retain their original representation. Node-budget
overflow also returns the original expression.

ExprSet runs the optimizer before compiling expressions only when it has a
QueryCtx with `optimizer.enabled=true`. Gluten must forward the Spark session
settings to Velox QueryConfig. Use this setting to enable the optimizer for a
query.

```sql
SET spark.gluten.sql.columnar.backend.velox.optimizer.enabled=true;
```

In QueryConfig, `optimizer.enabled` defaults to `false`. When a query enables
the optimizer, SwitchToIn is enabled by default in Velox.
Set `spark.gluten.sql.columnar.backend.velox.optimizer.switch_to_in_enabled=false`
to disable the rule, or set
`spark.gluten.sql.columnar.backend.velox.optimizer.dump_changes=true`
to log the selected before/after expressions. The process flag
`--velox_optimizer_enabled` defaults to `true`. Setting it to `false` disables
the optimizer process-wide.
`--velox_optimizer_switch_to_in=true` overrides the per-query SwitchToIn
setting when ExprSet runs the optimizer.

There is no process-global optimizer plan cache. Synthesized vector constants
stay within the execution pool that owns the ExprSet.

Build and run `velox_optimizer_tests` for graph invariants, cost extraction,
rule guards, pipeline fallbacks and Spark ExprSet execution tests. The
execution test covers dictionary inputs, selected rows, NULLs, repeated
batches and the existing expression evaluation cache in both modes.
