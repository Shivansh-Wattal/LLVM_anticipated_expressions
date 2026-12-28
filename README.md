# Hoisting anticipated expressions in LLVM

An LLVM pass that finds an expression computed on **every** path after a branch, computes it **once** before the branch, and removes the copies. The main benefit is smaller code.

```mermaid
flowchart LR
    subgraph before["Before: a * b appears twice"]
        direction TB
        b1["if (c)"] -->|"true"| b2["x = a * b"]:::redundant
        b1 -->|"false"| b3["y = a * b"]:::redundant
        b2 --> b4["use x or y"]
        b3 --> b4
    end
    subgraph after["After: a * b appears once"]
        direction TB
        a1["h = a * b<br/>if (c)"]:::hoisted -->|"true"| a2["(empty)"]
        a1 -->|"false"| a3["(empty)"]
        a2 --> a4["use h"]
        a3 --> a4
    end
    before ==> after
    classDef redundant fill:#F9D0C4,stroke:#B5543A,color:#1F1F1F
    classDef hoisted fill:#C9EBD0,stroke:#2E7D43,color:#1F1F1F
```

In every graph below, **red** blocks contain instructions the pass removes and **green** blocks contain the hoisted ones.

## The idea

An expression is **anticipated** at a point if every path from that point computes it before the program ends, using the same operand values. If so, it can be computed at that point instead, provided its operands are already available there.

Two things are easy to mix up:

- **Expression:** what is computed, such as `mul %n, %n`.
- **Instruction:** one place where it is computed. The same expression can appear as many instructions.

The analysis works on expressions. Two instructions are the same expression when they have the same opcode, type and operands, plus the same predicate for comparisons and the same callee for calls.

## The algorithm

```mermaid
flowchart TD
    S([Start]) --> G["1. Collect the expressions<br/>computed in each block"]
    G --> D["2. Work out which expressions<br/>are anticipated in each block"]
    D --> C["3. Group identical instructions"]
    C --> N["4. For each group of 2 or more, find the<br/>nearest block that dominates them all"]
    N --> Q{"Anticipated there, and<br/>operands available?"}
    Q -- no --> K["Skip this group"]
    Q -- yes --> H["5. Put one copy at the end of that block<br/>and replace all the others with it"]
    H --> R{"Any group left?"}
    K --> R
    R -- yes --> N
    R -- no --> X{"Did anything change?"}
    X -- yes --> U["6. Remove dead instructions"]
    U --> G
    X -- no --> E([Done])
```

### Step 1: collect expressions (GEN)

`GEN[B]` is the set of expressions computed in block `B`. Only instructions without side effects are considered: arithmetic, comparisons, casts, and calls that do not access memory. Loads, stores, PHI nodes, `alloca` and branches are ignored.

### Step 2: find anticipated expressions (IN and OUT)

This is a **backward** analysis, because it asks what happens *later*. Information flows from each block's successors:

```
OUT[B] = intersection of IN[S] over all successors S of B
IN[B]  = OUT[B] ∪ GEN[B]
```

- **Intersection**, because the expression must be computed on *every* path.
- Blocks that end the function have an empty `OUT`. All others start with every expression, and the sets shrink until nothing changes.
- The textbook version also subtracts a `KILL` set, for expressions whose operands change. In SSA form a value is never reassigned, so the pass leaves `KILL` empty and checks operand availability in step 4 instead.

### Steps 3 and 4: choose where to hoist

For each group of identical instructions, the pass takes their **nearest common dominator**: the closest block that every path to any of them goes through. It hoists only if:

1. the expression is in `IN` of that block, and
2. every operand is defined before the end of that block.

### Steps 5 and 6: hoist, clean up, repeat

One copy goes just before the block's final branch, all the originals are replaced by it, and dead instructions are removed. Then the whole process runs again, because one hoist can make another possible.

## Worked example

`simple_if_else` from [TEST.md](TEST.md) computes `n * n + n + 5` in both branches.

**Before**

```mermaid
flowchart TD
    entry["<b>entry</b><br/>%v3 = icmp ugt i32 %n, 2<br/>branch on %v3"]
    bb4["<b>bb4</b><br/>%v5 = mul i32 %n, %n<br/>%v6 = add i32 %v5, %n<br/>%v7 = add i32 %v6, 5"]:::redundant
    bb8["<b>bb8</b><br/>%v9 = mul i32 %n, %n<br/>%v10 = add i32 %v9, %n<br/>%v11 = add i32 %v10, 5"]:::redundant
    bb12["<b>bb12</b><br/>%v13 = phi i32 [ %v7, %bb4 ], [ %v11, %bb8 ]<br/>ret i32 %v13"]
    entry -->|"true"| bb4
    entry -->|"false"| bb8
    bb4 --> bb12
    bb8 --> bb12
    classDef redundant fill:#F9D0C4,stroke:#B5543A,color:#1F1F1F
```

**After**

```mermaid
flowchart TD
    entry["<b>entry</b><br/>%v3 = icmp ugt i32 %n, 2<br/>%h0 = mul i32 %n, %n<br/>%h1 = add i32 %h0, %n<br/>%h2 = add i32 %h1, 5<br/>branch on %v3"]:::hoisted
    bb4["<b>bb4</b>"]
    bb8["<b>bb8</b>"]
    bb12["<b>bb12</b><br/>%v13 = phi i32 [ %h2, %bb4 ], [ %h2, %bb8 ]<br/>ret i32 %v13"]
    entry -->|"true"| bb4
    entry -->|"false"| bb8
    bb4 --> bb12
    bb8 --> bb12
    classDef hoisted fill:#C9EBD0,stroke:#2E7D43,color:#1F1F1F
```

It takes three rounds, because each expression uses the result of the previous one. At first, `%v5 + %n` and `%v9 + %n` are *different* expressions, since `%v5` and `%v9` are different values.

| Round | Sets that matter | Hoisted into `entry` | Effect |
|---|---|---|---|
| 1 | `IN[bb4]` = {`n*n`, `v5+n`, `v6+5`}<br/>`IN[bb8]` = {`n*n`, `v9+n`, `v10+5`}<br/>`OUT[entry]` = {`n*n`} | `%h0 = mul %n, %n` | `%v5` and `%v9` both become `%h0` |
| 2 | `OUT[entry]` = {`h0+n`} | `%h1 = add %h0, %n` | `%v6` and `%v10` both become `%h1` |
| 3 | `OUT[entry]` = {`h1+5`} | `%h2 = add %h1, 5` | `%v7` and `%v11` both become `%h2` |
| 4 | `OUT[entry]` = { } | nothing | The pass stops |

## More examples, before and after

These are the other functions in [TEST.md](TEST.md). The graphs are generated from the real input and output of the pass. For readability, `%0` is shown as `%n`, block 4 as `bb4` and value 5 as `%v5`, and the instructions added by the pass are named `%h0`, `%h1` and so on.

### Three branches: `simple_if_else_multiple`

The common dominator of all three copies is `entry`, not `bb8`, so the expression moves up two levels.

**Before**

```mermaid
flowchart TD
    entry["<b>entry</b><br/>%v3 = icmp ugt i32 %n, 3<br/>branch on %v3"]
    bb4["<b>bb4</b><br/>%v5 = mul i32 %n, %n<br/>%v6 = add i32 %v5, %n<br/>%v7 = add i32 %v6, 5"]:::redundant
    bb8["<b>bb8</b><br/>%v9 = icmp ugt i32 %n, 2<br/>branch on %v9"]
    bb10["<b>bb10</b><br/>%v11 = mul i32 %n, %n<br/>%v12 = add i32 %v11, %n<br/>%v13 = add i32 %v12, 5"]:::redundant
    bb14["<b>bb14</b><br/>%v15 = mul i32 %n, %n<br/>%v16 = add i32 %v15, %n<br/>%v17 = add i32 %v16, 5"]:::redundant
    bb18["<b>bb18</b><br/>%v19 = phi i32 [ %v7, %bb4 ], [ %v13, %bb10 ], [ %v17, %bb14 ]<br/>ret i32 %v19"]
    entry -->|"true"| bb4
    entry -->|"false"| bb8
    bb4 --> bb18
    bb8 -->|"true"| bb10
    bb8 -->|"false"| bb14
    bb10 --> bb18
    bb14 --> bb18
    classDef redundant fill:#F9D0C4,stroke:#B5543A,color:#1F1F1F
```

**After**

```mermaid
flowchart TD
    entry["<b>entry</b><br/>%v3 = icmp ugt i32 %n, 3<br/>%h0 = mul i32 %n, %n<br/>%h1 = add i32 %h0, %n<br/>%h2 = add i32 %h1, 5<br/>branch on %v3"]:::hoisted
    bb4["<b>bb4</b>"]
    bb8["<b>bb8</b><br/>%v9 = icmp ugt i32 %n, 2<br/>branch on %v9"]
    bb10["<b>bb10</b>"]
    bb14["<b>bb14</b>"]
    bb18["<b>bb18</b><br/>%v19 = phi i32 [ %h2, %bb4 ], [ %h2, %bb10 ], [ %h2, %bb14 ]<br/>ret i32 %v19"]
    entry -->|"true"| bb4
    entry -->|"false"| bb8
    bb4 --> bb18
    bb8 -->|"true"| bb10
    bb8 -->|"false"| bb14
    bb10 --> bb18
    bb14 --> bb18
    classDef hoisted fill:#C9EBD0,stroke:#2E7D43,color:#1F1F1F
```

### Switch: `switch`

The same idea with more than two successors. All three cases compute `n * n + n + 3`.

**Before**

```mermaid
flowchart TD
    entry["<b>entry</b><br/>switch %n"]
    bb3["<b>bb3</b><br/>%v4 = mul i32 %n, %n<br/>%v5 = add i32 %v4, %n<br/>%v6 = add i32 %v5, 3"]:::redundant
    bb7["<b>bb7</b><br/>%v8 = mul i32 %n, %n<br/>%v9 = add i32 %v8, %n<br/>%v10 = add i32 %v9, 3"]:::redundant
    bb11["<b>bb11</b><br/>%v12 = mul i32 %n, %n<br/>%v13 = add i32 %v12, %n<br/>%v14 = add i32 %v13, 3"]:::redundant
    bb15["<b>bb15</b><br/>%v16 = phi i32 [ %v14, %bb11 ], [ %v10, %bb7 ], [ %v6, %bb3 ]<br/>ret i32 %v16"]
    entry -->|"0, 1"| bb3
    entry -->|"2, 3"| bb7
    entry -->|"default"| bb11
    bb3 --> bb15
    bb7 --> bb15
    bb11 --> bb15
    classDef redundant fill:#F9D0C4,stroke:#B5543A,color:#1F1F1F
```

**After**

```mermaid
flowchart TD
    entry["<b>entry</b><br/>%h0 = mul i32 %n, %n<br/>%h1 = add i32 %h0, %n<br/>%h2 = add i32 %h1, 3<br/>switch %n"]:::hoisted
    bb3["<b>bb3</b>"]
    bb7["<b>bb7</b>"]
    bb11["<b>bb11</b>"]
    bb15["<b>bb15</b><br/>%v16 = phi i32 [ %h2, %bb11 ], [ %h2, %bb7 ], [ %h2, %bb3 ]<br/>ret i32 %v16"]
    entry -->|"0, 1"| bb3
    entry -->|"2, 3"| bb7
    entry -->|"default"| bb11
    bb3 --> bb15
    bb7 --> bb15
    bb11 --> bb15
    classDef hoisted fill:#C9EBD0,stroke:#2E7D43,color:#1F1F1F
```

### Loop: `for_loop_invariant_expr`

Both paths out of the loop header `bb3` compute `n * n`, so it is hoisted into the header. The `srem` in the loop body is removed because its result is never used.

**Before**

```mermaid
flowchart TD
    entry["<b>entry</b>"]
    bb3["<b>bb3</b><br/>%v4 = phi i32 [ 0, %entry ], [ %v12, %bb9 ]<br/>%v5 = icmp ult i32 %v4, 10<br/>branch on %v5"]
    bb6["<b>bb6</b><br/>%v7 = mul nsw i32 %n, %n<br/>%v8 = srem i32 %v7, %n<br/>ret i32 %v8"]:::redundant
    bb9["<b>bb9</b><br/>%v10 = mul nsw i32 %n, %n<br/>%v11 = srem i32 %v10, %n<br/>%v12 = add i32 %v4, 1"]:::redundant
    entry --> bb3
    bb3 -->|"true"| bb9
    bb3 -->|"false"| bb6
    bb9 --> bb3
    classDef redundant fill:#F9D0C4,stroke:#B5543A,color:#1F1F1F
```

**After**

```mermaid
flowchart TD
    entry["<b>entry</b>"]
    bb3["<b>bb3</b><br/>%v4 = phi i32 [ 0, %entry ], [ %v12, %bb9 ]<br/>%v5 = icmp ult i32 %v4, 10<br/>%h0 = mul nsw i32 %n, %n<br/>branch on %v5"]:::hoisted
    bb6["<b>bb6</b><br/>%v8 = srem i32 %h0, %n<br/>ret i32 %v8"]
    bb9["<b>bb9</b><br/>%v12 = add i32 %v4, 1"]
    entry --> bb3
    bb3 -->|"true"| bb9
    bb3 -->|"false"| bb6
    bb9 --> bb3
    classDef hoisted fill:#C9EBD0,stroke:#2E7D43,color:#1F1F1F
```

The hoisted `mul` still runs on every iteration. Moving it out of the loop is the job of a different optimization, loop-invariant code motion.

### Function calls: `if_else_math_call`

`exp` is declared `readnone`, so its calls can be merged like arithmetic. The final additions use different constants and stay in their own branches.

**Before**

```mermaid
flowchart TD
    entry["<b>entry</b><br/>%v3 = icmp ugt i32 %n, 3<br/>branch on %v3"]
    bb4["<b>bb4</b><br/>%v5 = mul i32 %n, %n<br/>%v6 = uitofp i32 %v5 to double<br/>%v7 = uitofp i32 %n to double<br/>%v8 = call double @exp(double %v7)<br/>%v9 = fadd double %v6, %v8<br/>%v10 = fadd double %v9, 5.0<br/>%v11 = fptoui double %v10 to i32"]:::redundant
    bb12["<b>bb12</b><br/>%v13 = icmp ugt i32 %n, 2<br/>branch on %v13"]
    bb14["<b>bb14</b><br/>%v15 = mul i32 %n, %n<br/>%v16 = uitofp i32 %v15 to double<br/>%v17 = uitofp i32 %n to double<br/>%v18 = call double @exp(double %v17)<br/>%v19 = fadd double %v16, %v18<br/>%v20 = fadd double %v19, 3.0<br/>%v21 = fptoui double %v20 to i32"]:::redundant
    bb22["<b>bb22</b><br/>%v23 = mul i32 %n, %n<br/>%v24 = uitofp i32 %v23 to double<br/>%v25 = uitofp i32 %n to double<br/>%v26 = call double @exp(double %v25)<br/>%v27 = fadd double %v24, %v26<br/>%v28 = fadd double %v27, 1.0<br/>%v29 = fptoui double %v28 to i32"]:::redundant
    bb30["<b>bb30</b><br/>%v31 = phi i32 [ %v11, %bb4 ], [ %v21, %bb14 ], [ %v29, %bb22 ]<br/>ret i32 %v31"]
    entry -->|"true"| bb4
    entry -->|"false"| bb12
    bb4 --> bb30
    bb12 -->|"true"| bb14
    bb12 -->|"false"| bb22
    bb14 --> bb30
    bb22 --> bb30
    classDef redundant fill:#F9D0C4,stroke:#B5543A,color:#1F1F1F
```

**After**

```mermaid
flowchart TD
    entry["<b>entry</b><br/>%v3 = icmp ugt i32 %n, 3<br/>%h0 = mul i32 %n, %n<br/>%h1 = uitofp i32 %n to double<br/>%h2 = uitofp i32 %h0 to double<br/>%h3 = call double @exp(double %h1)<br/>%h4 = fadd double %h2, %h3<br/>branch on %v3"]:::hoisted
    bb4["<b>bb4</b><br/>%v10 = fadd double %h4, 5.0<br/>%v11 = fptoui double %v10 to i32"]
    bb12["<b>bb12</b><br/>%v13 = icmp ugt i32 %n, 2<br/>branch on %v13"]
    bb14["<b>bb14</b><br/>%v20 = fadd double %h4, 3.0<br/>%v21 = fptoui double %v20 to i32"]
    bb22["<b>bb22</b><br/>%v28 = fadd double %h4, 1.0<br/>%v29 = fptoui double %v28 to i32"]
    bb30["<b>bb30</b><br/>%v31 = phi i32 [ %v11, %bb4 ], [ %v21, %bb14 ], [ %v29, %bb22 ]<br/>ret i32 %v31"]
    entry -->|"true"| bb4
    entry -->|"false"| bb12
    bb4 --> bb30
    bb12 -->|"true"| bb14
    bb12 -->|"false"| bb22
    bb14 --> bb30
    bb22 --> bb30
    classDef hoisted fill:#C9EBD0,stroke:#2E7D43,color:#1F1F1F
```

### Repeated in one block: `if_else_multiple_redundant_exprs`

`bb9` computes `n * n` twice. All three copies are replaced by one.

**Before**

```mermaid
flowchart TD
    entry["<b>entry</b><br/>%v3 = icmp ugt i32 %n, 2<br/>branch on %v3"]
    bb4["<b>bb4</b><br/>%v5 = mul i32 %n, %n<br/>%v6 = add i32 %v5, %n<br/>%v7 = add i32 %v6, 5<br/>%v8 = add i32 %v7, 5"]:::redundant
    bb9["<b>bb9</b><br/>%v10 = mul i32 %n, %n<br/>%v11 = add i32 %v10, %n<br/>%v12 = add i32 %v11, 3<br/>%v13 = mul i32 %n, %n"]:::redundant
    bb14["<b>bb14</b><br/>%v15 = phi i32 [ %v8, %bb4 ], [ %v13, %bb9 ]<br/>%v16 = phi i32 [ %v7, %bb4 ], [ %v12, %bb9 ]<br/>%v17 = add i32 %v16, %v15<br/>ret i32 %v17"]
    entry -->|"true"| bb4
    entry -->|"false"| bb9
    bb4 --> bb14
    bb9 --> bb14
    classDef redundant fill:#F9D0C4,stroke:#B5543A,color:#1F1F1F
```

**After**

```mermaid
flowchart TD
    entry["<b>entry</b><br/>%v3 = icmp ugt i32 %n, 2<br/>%h0 = mul i32 %n, %n<br/>%h1 = add i32 %h0, %n<br/>branch on %v3"]:::hoisted
    bb4["<b>bb4</b><br/>%v7 = add i32 %h1, 5<br/>%v8 = add i32 %v7, 5"]
    bb9["<b>bb9</b><br/>%v12 = add i32 %h1, 3"]
    bb14["<b>bb14</b><br/>%v15 = phi i32 [ %v8, %bb4 ], [ %h0, %bb9 ]<br/>%v16 = phi i32 [ %v7, %bb4 ], [ %v12, %bb9 ]<br/>%v17 = add i32 %v16, %v15<br/>ret i32 %v17"]
    entry -->|"true"| bb4
    entry -->|"false"| bb9
    bb4 --> bb14
    bb9 --> bb14
    classDef hoisted fill:#C9EBD0,stroke:#2E7D43,color:#1F1F1F
```

## When the pass does nothing

### Not on every path: `not_anticipated_for_loop`

`n * n` is computed in the loop body `bb8`, but not on the path that leaves the loop through `bb7`. It also appears only once, so there is no copy to remove. The graph is the same before and after.

```mermaid
flowchart TD
    entry["<b>entry</b>"]
    bb3["<b>bb3</b><br/>%v4 = phi i32 [ undef, %entry ], [ %v10, %bb8 ]<br/>%v5 = phi i32 [ 0, %entry ], [ %v11, %bb8 ]<br/>%v6 = icmp ult i32 %v5, 10<br/>branch on %v6"]
    bb7["<b>bb7</b><br/>ret i32 %v4"]
    bb8["<b>bb8</b><br/>%v9 = mul nsw i32 %n, %n<br/>%v10 = srem i32 %v9, %n<br/>%v11 = add i32 %v5, 1"]
    entry --> bb3
    bb3 -->|"true"| bb8
    bb3 -->|"false"| bb7
    bb8 --> bb3
```

### Different operands: `not_anticipated_switch`

Both branches multiply and add, but `bb3` works on `%v4` and `bb8` on `%n`. The expressions are different, so nothing is hoisted.

```mermaid
flowchart TD
    entry["<b>entry</b><br/>switch %n"]
    bb3["<b>bb3</b><br/>%v4 = urem i32 %n, 2<br/>%v5 = mul i32 %v4, %v4<br/>%v6 = add i32 %v5, %v4<br/>%v7 = add i32 %v6, 3"]
    bb8["<b>bb8</b><br/>%v9 = mul i32 %n, %n<br/>%v10 = add i32 %v9, %n<br/>%v11 = add i32 %v10, 2"]
    bb12["<b>bb12</b><br/>%v13 = phi i32 [ %v11, %bb8 ], [ %v7, %bb3 ]<br/>ret i32 %v13"]
    entry -->|"0, 1, 2"| bb3
    entry -->|"default"| bb8
    bb3 --> bb12
    bb8 --> bb12
```

### Values in memory: `if_else_memory`

This is unoptimized code that loads its operands from memory each time. Every load gives a new value, so the pass sees no matching expressions.

<details>
<summary><b>Show the graph (same before and after)</b></summary>

```mermaid
flowchart TD
    entry["<b>entry</b><br/>%v3 = alloca i32<br/>%v4 = alloca i32<br/>%v5 = alloca ptr<br/>%v6 = alloca i32<br/>store i32 0, ptr %v3<br/>store i32 %n, ptr %v4<br/>store ptr %argv, ptr %v5<br/>%v7 = load i32, ptr %v4<br/>store i32 %v7, ptr %v6<br/>%v8 = load i32, ptr %v6<br/>%v9 = icmp ugt i32 %v8, 2<br/>branch on %v9"]
    bb10["<b>bb10</b><br/>%v11 = load i32, ptr %v6<br/>%v12 = load i32, ptr %v6<br/>%v13 = mul i32 %v11, %v12<br/>%v14 = load i32, ptr %v6<br/>%v15 = add i32 %v13, %v14<br/>%v16 = add i32 %v15, 5<br/>store i32 %v16, ptr %v6"]
    bb17["<b>bb17</b><br/>%v18 = load i32, ptr %v6<br/>%v19 = load i32, ptr %v6<br/>%v20 = mul i32 %v18, %v19<br/>%v21 = load i32, ptr %v6<br/>%v22 = add i32 %v20, %v21<br/>%v23 = add i32 %v22, 3<br/>store i32 %v23, ptr %v6"]
    bb24["<b>bb24</b><br/>%v25 = load i32, ptr %v6<br/>ret i32 %v25"]
    entry -->|"true"| bb10
    entry -->|"false"| bb17
    bb10 --> bb24
    bb17 --> bb24
```

</details>

## Results

| Function | Expressions hoisted | Rounds that hoisted | Instructions before | Instructions after |
|---|---|---|---|---|
| `simple_if_else` | 3 | 3 | 12 | 9 |
| `simple_if_else_multiple` | 3 | 3 | 18 | 12 |
| `if_else_memory` | 0 | 0 | 30 | 30 |
| `for_loop_invariant_expr` | 1 | 1 | 11 | 9 |
| `switch` | 3 | 3 | 15 | 9 |
| `if_else_math_call` | 5 | 3 | 30 | 20 |
| `if_else_multiple_redundant_exprs` | 2 | 2 | 16 | 13 |
| `not_anticipated_for_loop` | 0 | 0 | 10 | 10 |
| `not_anticipated_switch` | 0 | 0 | 12 | 12 |

The pass was built from the source files in this repository and run on every function in [TEST.md](TEST.md), using an LLVM 23 development build. All 49 `CHECK` lines hold. They were checked with a small script that follows FileCheck's rules, because FileCheck itself was not installed.

## Running it

The pass is built as part of LLVM, so you need an `llvm-project` checkout. Run the commands below from its top folder.

**1. Copy the two new files.** Replace `/path/to/repo` with the location of this repository.

```bash
cp /path/to/repo/HoistAnticipatedExpressions.h llvm/include/llvm/Transforms/Scalar/
cp /path/to/repo/HoistAnticipatedExpressions.cpp llvm/lib/Transforms/Scalar/
```

**2. Register the pass.** Add one line to each of these LLVM files, next to the similar lines already there:

| File in `llvm-project` | Line to add |
|---|---|
| `llvm/lib/Passes/PassBuilder.cpp` | `#include "llvm/Transforms/Scalar/HoistAnticipatedExpressions.h"` |
| `llvm/lib/Passes/PassRegistry.def` | `FUNCTION_PASS("hoist-anticipated-expressions", HoistAnticipatedExpressionsPass())` |
| `llvm/lib/Transforms/Scalar/CMakeLists.txt` | `HoistAnticipatedExpressions.cpp` |

This repository has full copies of these three files with the line already added. Use them to see where each line goes. Copying them over your own is only safe if your checkout is the same LLVM version, because the rest of each file changes between versions.

**3. Build `opt` and `FileCheck`.**

```bash
cmake -S llvm -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build opt FileCheck
```

**4. Run the tests.** Copy the code from [TEST.md](TEST.md), without the ` ``` ` lines, into `test.ll`, then:

```bash
build/bin/opt -passes=hoist-anticipated-expressions -S test.ll | build/bin/FileCheck test.ll
```

No output means that every check passed. To draw a function's control-flow graph yourself, `opt -passes=dot-cfg` writes one Graphviz file per function.

## Limitations

**Missed opportunities**

- `a + b` and `b + a` are treated as different expressions.
- If any copy lies outside the region where the expression is anticipated, the whole group is skipped, even if the other copies could be merged.
- PHI nodes whose inputs have all become the same value are left in place, as in `bb12` of the worked example.

**Known problems**

These do not affect the examples above, but were reproduced with other inputs:

- A division can be moved above a check that protects it, such as a call that exits when the divisor is 0.
- Flags are not merged: combining `add nsw` with a plain `add` can keep `nsw`. The same applies to result ranges on calls.
- Calls through two different function pointers are treated as equal if their arguments match.
- `convergent` calls are hoisted, and code can be placed before a `catchswitch`, which is not valid IR.
- Some inputs make the pass read an instruction that it has already deleted.
