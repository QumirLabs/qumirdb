(block
  (use qumirdb)

  ;; The aggregate stage. Its words (KernelParams.Words, AggregateStageWords):
  ;; the layout its table starts in (0 swiss, 1 rows), the swiss slots, the
  ;; groups a table in the row layout starts with, the groups at which a swiss
  ;; table that must grow moves to the row layout instead (0 never), the groups
  ;; that move sizes the rows for (0 twice the groups it moves), then the count
  ;; and the indices of the string metadata buffers of the table.
  ;;
  ;; It folds every batch of input 0 into its table and, at the end of the
  ;; input, emits the groups as one batch and finishes. The batch's owner
  ;; record comes from the Finalize entry point.

  ;; The state: the query's entry points, the table and the words. Dispatch
  ;; serves the table operations `op`, with `arg`:
  ;;   0 init a swiss table of arg slots (a power of two of at least 8) with the
  ;;     groups that exist over an empty input; 6 the same without them
  ;;   1 fold the rows of the batch from row arg on
  ;;   3 init the row layout (aggregation_rows.oz) with entries for arg groups
  ;;   7 add the empty-input group whose leading key is arg (after 6)
  ;; Inits and 7 return 0 on failure, 1 a negative value. An operation the
  ;; kernel does not serve returns 0, as 3 without the row layout.
  ;; Finalize turns the table into a batch and destroys it.
  (type AggregateState <struct
    (Dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
    (Finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)
    (Table <ptr HashTable>)
    ;; The number the instrumentation knows the table by: the id of a grouping set.
    (Id i64)
    ;; 0 before the table is initialized, 1 while it folds batches, 2 once its
    ;; groups went out.
    (Phase i64)
    (Rows bool)
    (Slots i64)
    (InitialGroups i64)
    (RowSwitchGroups i64)
    (RowExpectedGroups i64)
    (StringBufferCount i64)
    (StringBuffers <ptr i64>)>)

  ;; The state of the grouping-sets stage below.
  (type GroupingSet <struct
    (Aggregate <ptr AggregateState>)
    ;; The id of the set whose groups it folds, or -1 for the input rows.
    (Parent i64)
    ;; Groups by no key column.
    (Empty bool)
    ;; 1 for each key column it groups by, else 0.
    (Grouped <ptr i64>)>)

  (type GroupingSetsState <struct
    ;; In emission order.
    (Sets <ptr GroupingSet>)
    (Count i64)
    (Keys i64)
    ;; The rows as a set sees them. Its Columns start a buffer of ViewBytes
    ;; that the folds share, with the ids and the NULL mask behind them.
    (View <ptr TRowSet>)
    (ViewBytes i64)
    ;; 0 before the tables are initialized, 1 while they fold the input, 2 while
    ;; the sets go out.
    (Phase i64)
    ;; The sets that went out.
    (Emitted i64)>)

  ;; The state of the partial phase below.
  (type PartialAggregateState <struct
    (Aggregate <ptr AggregateState>)
    ;; Whether its pipeline can hand rows through (the pipeline's tail).
    (PassThrough bool)
    (SampleRows i64)
    (MinReduction i64)
    (MaxGroups i64)
    (HashedRows i64)
    ;; The groups of the tables emitted so far.
    (EmittedGroups i64)
    (PassingThrough bool)>)

  ;; The state of the windowed aggregate below: an aggregate per open window.
  (type OpenWindow <struct (Start u64) (Aggregate <ptr AggregateState>)>)

  (type WindowedAggregateState <struct
    ;; What the aggregate of a window is created from.
    (Params <ptr KernelParams>)
    (Dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
    (Finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)
    (Column i64)
    (Width i64)
    ;; The `late` of the stream, 1 for drop: the rows of closed windows dropped count in the task's
    ;; LateWindowRows (KernelCounters); with fail they fail the query (its Failure).
    (Drop i64)
    ;; stream:max_window_groups, and the groups of the tables of the open windows: more fail the
    ;; query (its Failure), which prints the bound by the EValueKind Time.
    (MaxGroups i64)
    (Groups i64)
    (Time i64)
    ;; The open windows by start. The first Emitted went out in this flush, or since the end.
    (Windows <ptr OpenWindow>)
    (Count i64)
    (Capacity i64)
    (Emitted i64)
    ;; The largest bound taken: every window that starts before it has closed.
    (Bound u64)
    (Ended bool)
    ;; The instrumentation ids of the windows that went out, Capacity of them, for the windows that
    ;; open next; Ids counts those handed out, so they stay as few as the windows open at once.
    (Free <ptr i64>)
    (FreeCount i64)
    (Ids i64)>)

  (fun qdb_aggregate_create
       ((var params <ptr KernelParams>)
        (var dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
        (var finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)) -> <ptr u8>
    (block
      (var word_size = (call builtin::sizeof (cast 0 <ptr i64>)))
      ;; The table operations expect a zeroed table.
      (var table = (cast (call qdb_alloc_zeroed (call builtin::sizeof (cast 0 <ptr HashTable>))) <ptr HashTable>))
      ;; Set once: no operation of the table resets it, not even a flush.
      (field_assign (index table 0) CacheBytes (field (index params 0) CacheBytes))
      (var words = (field (index params 0) Words))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr AggregateState>)))
                         <ptr AggregateState>))
      (= state [0] (: (struct ((Dispatch dispatch) (Finalize finalize) (Table table)
                               (Id 0) (Phase 0)
                               (Rows (== (index words 0) 1))
                               (Slots (index words 1))
                               (InitialGroups (index words 2))
                               (RowSwitchGroups (index words 3))
                               (RowExpectedGroups (index words 4))
                               (StringBufferCount (index words 5))
                               (StringBuffers
                                 (cast (+ (cast words i64) (* 6 word_size)) <ptr i64>))))
                      AggregateState))
      (return (cast state <ptr u8>))))

  ;; Reports the table to the task's instrumentation, which measures its string
  ;; metadata buffers too.
  (fun qdb_aggregate_observe ((var aggregate AggregateState))
    (block
      (call qdb_observe_hash
        (field aggregate Table) (field aggregate Id) 0
        (field aggregate StringBuffers) (field aggregate StringBufferCount))))

  ;; Initializes the table as the words plan it; `swiss_init` is the operation
  ;; that inits a swiss one, 0 or 6. `batch` is any rowset: these operations do
  ;; not read it. False when the table cannot be initialized. The caller reports
  ;; the table.
  (fun qdb_aggregate_init
       ((var aggregates <ptr AggregateState>) (var batch <ref TRowSet>) (var swiss_init i64))
       -> bool
    (block
      (var aggregate = (index aggregates 0))
      (var dispatch = (field aggregate Dispatch))
      (var table = (field aggregate Table))
      (var initialized = 0)
      (if (field aggregate Rows)
        (block
          (= initialized (call dispatch (index table 0) batch (field aggregate InitialGroups) 3)))
        (block
          (= initialized (call dispatch (index table 0) batch (field aggregate Slots) swiss_init))))
      (if (== initialized 0)
        (block (return #f)))
      (field_assign (index table 0) RowSwitchGroups (field aggregate RowSwitchGroups))
      (field_assign (index table 0) RowExpectedGroups (field aggregate RowExpectedGroups))
      (field_assign (index aggregates 0) Phase 1)
      (return #t)))

  ;; Folds each batch of input 0 into the table; at the end of the input fills
  ;; output with the groups and finishes. A table operation that fails returns
  ;; ERROR.
  (fun qdb_aggregate_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var aggregates = (cast state <ptr AggregateState>))
      (var aggregate = (index aggregates 0))
      ;; The call without input asks for the next output: the groups go out
      ;; with the end of the input.
      (if (== port (call qdb_kernel_no_input))
        (block
          (if (== (field aggregate Phase) 2)
            (block (return (call qdb_kernel_finished))))
          (return (call qdb_kernel_need_input 0))))
      (if (== (field aggregate Phase) 0)
        (block
          (if (! (call qdb_aggregate_init aggregates output 0))
            (block (return (call qdb_kernel_error))))
          (call qdb_aggregate_observe aggregate)))
      (var table = (field aggregate Table))
      (if (== (cast input i64) 0)
        (block
          (field_assign (index aggregates 0) Phase 2)
          (if (< (call (field aggregate Finalize) (index table 0) output) 0)
            (block (return (call qdb_kernel_error))))
          (call qdb_observe_hash_released (field aggregate Id))
          (return (call qdb_kernel_finished))))
      (if (< (call (field aggregate Dispatch) (index table 0) (index input 0) 0 1) 0)
        (block (return (call qdb_kernel_error))))
      (call qdb_aggregate_observe aggregate)
      (return (call qdb_kernel_need_input 0))))

  ;; The grouping-sets stage: an aggregate per set. A set with a superset folds
  ;; the groups of the smallest one with the merge program; the others fold the
  ;; input rows. A set sees its rows as a view: a leading i32 column with the
  ;; set's id, then the key columns it does not group by turned NULL.
  ;;
  ;; Its words (GroupingSetsStageWords): the count of sets, the count of key
  ;; columns, the count A of the words of the input program's aggregate, then per
  ;; set, supersets first: its id, the id of its superset (-1 for the input), the
  ;; count of the key columns it groups by and a word per key column, 1 if it
  ;; groups by it; then the words of the input program's aggregate and those of
  ;; the merge program's.
  ;;
  ;; At the end of the input it emits a set per call, supersets first, and
  ;; finishes with the last one. The table of an empty set holds its one group
  ;; from the start.

  ;; The params of a part of a stage, whose words start at `offset` of the stage's.
  (fun qdb_aggregate_params ((var params <ptr KernelParams>) (var offset i64)) -> <ptr KernelParams>
    (block
      (var word_size = (call builtin::sizeof (cast 0 <ptr i64>)))
      (var part = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr KernelParams>)))
                        <ptr KernelParams>))
      (= part [0] (index params 0))
      (field_assign (index part 0) Words
        (cast (+ (cast (field (index params 0) Words) i64) (* offset word_size)) <ptr i64>))
      (return part)))

  (fun qdb_grouping_sets_create
       ((var params <ptr KernelParams>)
        (var dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
        (var finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)
        (var merge_dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
        (var merge_finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)) -> <ptr u8>
    (block
      (var word_size = (call builtin::sizeof (cast 0 <ptr i64>)))
      (var words = (field (index params 0) Words))
      (var count = (index words 0))
      (var keys = (index words 1))
      (var programs = (+ 3 (* count (+ 3 keys))))
      (var input = (call qdb_aggregate_params params programs))
      (var merge = (call qdb_aggregate_params params (+ programs (index words 2))))
      (var sets =
        (cast (call qdb_alloc (* count (call builtin::sizeof (cast 0 <ptr GroupingSet>))))
              <ptr GroupingSet>))
      (var i = 0)
      (while (< i count)
        (block
          (var at = (+ 3 (* i (+ 3 keys))))
          (var parent = (index words (+ at 1)))
          (var empty = (== (index words (+ at 2)) 0))
          (var aggregate = (cast 0 <ptr u8>))
          (if (< parent 0)
            (block (= aggregate (call qdb_aggregate_create input dispatch finalize)))
            (block (= aggregate (call qdb_aggregate_create merge merge_dispatch merge_finalize))))
          (var aggregates = (cast aggregate <ptr AggregateState>))
          (field_assign (index aggregates 0) Id (index words at))
          ;; One group needs only the smallest swiss table.
          (if empty
            (block
              (field_assign (index aggregates 0) Rows #f)
              (field_assign (index aggregates 0) Slots 8)))
          (= sets [i] (: (struct ((Aggregate aggregates) (Parent parent) (Empty empty)
                                  (Grouped (cast (+ (cast words i64) (* (+ at 3) word_size))
                                                 <ptr i64>))))
                         GroupingSet))
          (= i (+ i 1))))
      (var view = (cast (call qdb_alloc_zeroed (call builtin::sizeof (cast 0 <ptr TRowSet>)))
                        <ptr TRowSet>))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr GroupingSetsState>)))
                         <ptr GroupingSetsState>))
      (= state [0] (: (struct ((Sets sets) (Count count) (Keys keys) (View view) (ViewBytes 0)
                               (Phase 0) (Emitted 0)))
                      GroupingSetsState))
      (return (cast state <ptr u8>))))

  ;; Initializes the table of every set. `batch` is any rowset. False when a
  ;; table cannot be initialized.
  (fun qdb_grouping_sets_init ((var sets GroupingSetsState) (var batch <ref TRowSet>)) -> bool
    (block
      (var all = (field sets Sets))
      (var i = 0)
      (while (< i (field sets Count))
        (block
          (var aggregates = (field (index all i) Aggregate))
          (if (! (call qdb_aggregate_init aggregates batch 6))
            (block (return #f)))
          (var aggregate = (index aggregates 0))
          (if (field (index all i) Empty)
            (block
              (var table = (field aggregate Table))
              (if (== (call (field aggregate Dispatch) (index table 0) batch (field aggregate Id) 7) 0)
                (block (return #f)))))
          (call qdb_aggregate_observe aggregate)
          (= i (+ i 1))))
      (return #t)))

  ;; Folds `rows` into the sets aggregated from them: the groups of set `parent`,
  ;; or a batch of the input when it is -1. False when a table fails.
  (fun qdb_grouping_sets_fold
       ((var states <ptr GroupingSetsState>) (var parent i64) (var rows <ref TRowSet>)) -> bool
    (block
      (var sets = (index states 0))
      (var n = (field rows RowCount))
      (if (== n 0)
        (block (return #t)))
      ;; The groups of a set come with its id column, the input without one.
      (var skip = 0)
      (if (>= parent 0)
        (block (= skip 1)))
      (var count = (- (field rows ColumnCount) skip))
      (var view = (field sets View))
      (var ids_at = (* (+ count 1) (call builtin::sizeof (cast 0 <ptr TColumn>))))
      (var nulls_at = (+ ids_at (* n (call builtin::sizeof (cast 0 <ptr i32>)))))
      (var mask_bytes = (call qdb_mask_bytes n))
      (var bytes = (+ nulls_at mask_bytes))
      (var columns = (field (index view 0) Columns))
      (if (> bytes (field sets ViewBytes))
        (block
          (call qdb_free (cast columns <ptr i8>))
          (= columns (cast (call qdb_alloc bytes) <ptr TColumn>))
          (field_assign (index states 0) ViewBytes bytes)))
      (var ids = (cast (+ (cast columns i64) ids_at) <ptr i32>))
      (var nulls = (cast (+ (cast columns i64) nulls_at) <ptr u8>))
      ;; All bits 0: every row NULL.
      (var b = 0)
      (while (< b mask_bytes)
        (block
          (= nulls [b] (: 0 u8))
          (= b (+ b 1))))
      (= view [0] rows)
      (field_assign (index view 0) Columns columns)
      (field_assign (index view 0) ColumnCount (+ count 1))
      (field_assign (index columns 0) Data (cast ids <ptr i8>))
      (field_assign (index columns 0) DataBitOffset (: 0 i32))
      (field_assign (index columns 0) Mask (cast 0 <ptr u8>))
      (field_assign (index columns 0) MaskBitOffset (: 0 i32))
      (field_assign (index columns 0) Offsets (cast 0 <ptr i64>))
      (field_assign (index columns 0) OffsetWidth (: 0 u8))
      (field_assign (index columns 0) Dictionary (cast 0 <ptr StringDictionary>))
      (var source = (field rows Columns))
      (var all = (field sets Sets))
      (var i = 0)
      (while (< i (field sets Count))
        (block
          (var set = (index all i))
          (if (== (field set Parent) parent)
            (block
              (var aggregates = (field set Aggregate))
              (var id = (cast (field (index aggregates 0) Id) i32))
              (var r = 0)
              (while (< r n)
                (block
                  (= ids [r] id)
                  (= r (+ r 1))))
              (var grouped = (field set Grouped))
              (var c = 0)
              (while (< c count)
                (block
                  (= columns [(+ c 1)] (index source (+ c skip)))
                  (if (&& (< c (field sets Keys)) (== (index grouped c) 0))
                    (block
                      (field_assign (index columns (+ c 1)) Mask nulls)
                      (field_assign (index columns (+ c 1)) MaskBitOffset (: 0 i32))))
                  (= c (+ c 1))))
              ;; A fold leaves the output alone, so any rowset will do.
              (if (< (call qdb_aggregate_execute (cast aggregates <ptr u8>) 0 view rows) 0)
                (block (return #f)))))
          (= i (+ i 1))))
      (return #t)))

  ;; Fills output with the groups of the next set and folds them into the sets
  ;; aggregated from it.
  (fun qdb_grouping_sets_emit ((var states <ptr GroupingSetsState>) (var output <ref TRowSet>)) -> i64
    (block
      (var sets = (index states 0))
      (var all = (field sets Sets))
      (var aggregates = (field (index all (field sets Emitted)) Aggregate))
      (var id = (field (index aggregates 0) Id))
      (var status = (call qdb_aggregate_execute
                      (cast aggregates <ptr u8>) 0 (cast 0 <ptr TRowSet>) output))
      (if (== status (call qdb_kernel_error))
        (block (return status)))
      (if (! (call qdb_grouping_sets_fold states id output))
        (block (return (call qdb_kernel_error))))
      (field_assign (index states 0) Emitted (+ (field sets Emitted) 1))
      (if (< (+ (field sets Emitted) 1) (field sets Count))
        (block (return (call qdb_kernel_has_output))))
      ;; Its buffer grew with the largest set that was folded on.
      (var view = (field sets View))
      (call qdb_free (cast (field (index view 0) Columns) <ptr i8>))
      (return (call qdb_kernel_finished))))

  ;; Folds each batch of input 0 into the sets aggregated from the input; at its
  ;; end emits the sets. A table operation that fails returns ERROR.
  (fun qdb_grouping_sets_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var states = (cast state <ptr GroupingSetsState>))
      (var sets = (index states 0))
      (if (== port (call qdb_kernel_no_input))
        (block
          (if (== (field sets Phase) 2)
            (block (return (call qdb_grouping_sets_emit states output))))
          (return (call qdb_kernel_need_input 0))))
      (if (== (field sets Phase) 0)
        (block
          (if (! (call qdb_grouping_sets_init sets output))
            (block (return (call qdb_kernel_error))))
          (field_assign (index states 0) Phase 1)))
      (if (== (cast input i64) 0)
        (block
          (field_assign (index states 0) Phase 2)
          (return (call qdb_grouping_sets_emit states output))))
      (if (! (call qdb_grouping_sets_fold states -1 (index input 0)))
        (block (return (call qdb_kernel_error))))
      (return (call qdb_kernel_need_input 0))))

  ;; The partial phase of a grouped cascade, the sink of a pipeline
  ;; (pipeline.oz): a bounded aggregate table that reduces one lane's rows
  ;; before the exchange (Larson, ICDE 2002). Once hashing stops paying for
  ;; itself, the pipeline's tail, a pass-through project, turns the rest of the
  ;; rows into single-row partial states, which the final phase merges like any
  ;; other partial output. Without a pass-through it only bounds the table.
  ;;
  ;; Its words (PartialAggregateStageWords): the rows of the sample, the rows per
  ;; group below which hashing does not pay, the groups at which the table emits
  ;; its groups and restarts empty, 1 when the pipeline can hand rows through,
  ;; then the aggregate's words.
  (fun qdb_partial_aggregate_create
       ((var params <ptr KernelParams>)
        (var dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
        (var finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var aggregate = (call qdb_aggregate_create (call qdb_aggregate_params params 4)
                         dispatch finalize))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr PartialAggregateState>)))
                         <ptr PartialAggregateState>))
      (= state [0] (: (struct ((Aggregate (cast aggregate <ptr AggregateState>))
                               (PassThrough (!= (index words 3) 0))
                               (SampleRows (index words 0))
                               (MinReduction (index words 1))
                               (MaxGroups (index words 2))
                               (HashedRows 0)
                               (EmittedGroups 0)
                               (PassingThrough #f)))
                      PartialAggregateState))
      (return (cast state <ptr u8>))))

  ;; Emits the groups of the table; the next batch starts a new one.
  (fun qdb_partial_aggregate_emit ((var aggregates <ptr AggregateState>) (var output <ref TRowSet>))
       -> i64
    (block
      (var status = (call qdb_aggregate_execute
                      (cast aggregates <ptr u8>) 0 (cast 0 <ptr TRowSet>) output))
      (if (== status (call qdb_kernel_error))
        (block (return status)))
      (field_assign (index aggregates 0) Phase 0)
      (return (call qdb_kernel_need_input 0))))

  ;; Whether the rows pass through: the pipeline then runs its tail instead.
  (fun qdb_partial_aggregate_passing ((var state <ptr u8>)) -> bool
    (block
      (var partials = (cast state <ptr PartialAggregateState>))
      (return (field (index partials 0) PassingThrough))))

  ;; Folds each batch of input 0 into the table as the aggregate stage does,
  ;; emitting the table early when it reaches MaxGroups, or for good when its
  ;; reduction falls below MinReduction: the pipeline's tail then takes the rest.
  (fun qdb_partial_aggregate_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var partials = (cast state <ptr PartialAggregateState>))
      (var partial = (index partials 0))
      (var aggregates = (field partial Aggregate))
      (var status = (call qdb_aggregate_execute (cast aggregates <ptr u8>) port input output))
      ;; Only a folded batch moves the policy.
      (if (== port (call qdb_kernel_no_input))
        (block (return status)))
      (if (|| (== (cast input i64) 0) (!= status (call qdb_kernel_need_input 0)))
        (block (return status)))
      (var table = (field (index aggregates 0) Table))
      (var groups = (field (index table 0) Size))
      (var rows = (+ (field partial HashedRows)
                     (call qdb_selected_rows (field (index input 0) Selection) (field (index input 0) RowCount))))
      (field_assign (index partials 0) HashedRows rows)
      ;; The reduction counts every group the lane produced, emitted or held: a
      ;; table that is emptied often has not reduced its rows.
      (if (field partial PassThrough)
        (block
          ;; Too many groups for the whole sample are too many before it ends, so
          ;; a lane shorter than the sample can stop too.
          (if (< rows (field partial SampleRows))
            (block (= rows (field partial SampleRows))))
          (if (< (// rows (field partial MinReduction)) (+ (field partial EmittedGroups) groups))
            (block
              (field_assign (index partials 0) PassingThrough #t)
              (return (call qdb_partial_aggregate_emit aggregates output))))))
      (if (>= groups (field partial MaxGroups))
        (block
          (field_assign (index partials 0) EmittedGroups (+ (field partial EmittedGroups) groups))
          (return (call qdb_partial_aggregate_emit aggregates output))))
      (return status)))

  ;; The windowed final aggregate, the sink of a pipeline over the windows of HOP: the first key of
  ;; its groups is the window start, held by an input column. It keeps an aggregate per open window,
  ;; so a window that closes leaves whole and the tables never delete a group. A watermark of bound b
  ;; closes the windows that start before b: HOP's bound promises that every later row belongs to
  ;; windows that start at or after it (Akidau et al., PVLDB 8(12) 2015). Each flush call emits one
  ;; such window, the earliest first, and frees it; then the bound passes on, as no later output row
  ;; has a window that starts before it. The end of the input emits the windows left, in start order.
  ;;
  ;; Its words (WindowedAggregateStageWords): the input column of the window start and its width in
  ;; bytes, 1 when it drops a late row, the most groups of its open windows, the EValueKind of its
  ;; time, then the words of the aggregate of a window.
  (fun qdb_windowed_aggregate_create
       ((var params <ptr KernelParams>)
        (var dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
        (var finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var capacity = 8)
      (var windows = (cast (call qdb_alloc (* capacity (call builtin::sizeof (cast 0 <ptr OpenWindow>))))
                           <ptr OpenWindow>))
      (var free = (cast (call qdb_alloc (* capacity (call builtin::sizeof (cast 0 <ptr i64>)))) <ptr i64>))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr WindowedAggregateState>)))
                         <ptr WindowedAggregateState>))
      (= state [0] (: (struct ((Params (call qdb_aggregate_params params 5))
                               (Dispatch dispatch) (Finalize finalize)
                               (Column (index words 0)) (Width (index words 1))
                               (Drop (index words 2))
                               (MaxGroups (index words 3)) (Groups 0) (Time (index words 4))
                               (Windows windows) (Count 0) (Capacity capacity) (Emitted 0)
                               (Bound (: 0 u64)) (Ended #f)
                               (Free free) (FreeCount 0) (Ids 0)))
                      WindowedAggregateState))
      (return (cast state <ptr u8>))))

  ;; The aggregate of the window that starts at `start`, an open one, opened when it is new; null
  ;; when its table cannot be initialized.
  (fun qdb_windowed_aggregate_window
       ((var states <ptr WindowedAggregateState>) (var start u64) (var batch <ref TRowSet>))
       -> <ptr AggregateState>
    (block
      (var windowed = (index states 0))
      (var windows = (field windowed Windows))
      (var count = (field windowed Count))
      ;; The first window that starts at or after `start`. Windows mostly open in start order, so
      ;; the last one is tried before the search.
      (var at = count)
      (if (&& (> count 0) (<= start (field (index windows (- count 1)) Start)))
        (block
          (var low = 0)
          (= at (- count 1))
          (while (< low at)
            (block
              (var middle = (>> (+ low at) 1))
              (if (< (field (index windows middle) Start) start)
                (block (= low (+ middle 1)))
                (block (= at middle)))))))
      (if (&& (< at count) (== (field (index windows at) Start) start))
        (block (return (field (index windows at) Aggregate))))
      (var aggregates = (cast (call qdb_aggregate_create (field windowed Params) (field windowed Dispatch)
                                (field windowed Finalize))
                              <ptr AggregateState>))
      ;; A window opens with its first row: its table has no groups of an empty input.
      (if (! (call qdb_aggregate_init aggregates batch 6))
        (block (return (cast 0 <ptr AggregateState>))))
      (var free = (field windowed Free))
      (var free_count = (field windowed FreeCount))
      (if (> free_count 0)
        (block
          (field_assign (index aggregates 0) Id (index free (- free_count 1)))
          (field_assign (index states 0) FreeCount (- free_count 1)))
        (block
          (field_assign (index aggregates 0) Id (field windowed Ids))
          (field_assign (index states 0) Ids (+ (field windowed Ids) 1))))
      (call qdb_aggregate_observe (index aggregates 0))
      (if (== count (field windowed Capacity))
        (block
          (var bytes = (* count (call builtin::sizeof (cast 0 <ptr OpenWindow>))))
          (= windows (cast (call qdb_realloc (cast windows <ptr i8>) bytes (* bytes 2)) <ptr OpenWindow>))
          (field_assign (index states 0) Windows windows)
          (var free_bytes = (* count (call builtin::sizeof (cast 0 <ptr i64>))))
          (field_assign (index states 0) Free
            (cast (call qdb_realloc (cast free <ptr i8>) free_bytes (* free_bytes 2)) <ptr i64>))
          (field_assign (index states 0) Capacity (* count 2))))
      (var i = count)
      (while (> i at)
        (block
          (= windows [i] (index windows (- i 1)))
          (= i (- i 1))))
      (= windows [at] (: (struct ((Start start) (Aggregate aggregates))) OpenWindow))
      (field_assign (index states 0) Count (+ count 1))
      (return aggregates)))

  ;; The window start of row r of `data`, a column `width` bytes wide. A start is never negative,
  ;; so a signed column reads the same unsigned.
  (fun qdb_window_start ((var data <ptr i8>) (var width i64) (var r i64)) -> u64
    (block
      (if (== width 8)
        (block
          (var starts64 = (cast data <ptr u64>))
          (return (index starts64 r))))
      (if (== width 4)
        (block
          (var starts32 = (cast data <ptr u32>))
          (return (cast (index starts32 r) u64))))
      (if (== width 2)
        (block
          (var starts16 = (cast data <ptr u16>))
          (return (cast (index starts16 r) u64))))
      (var starts8 = (cast data <ptr u8>))
      (return (cast (index starts8 r) u64))))

  ;; The end of the run of the window of row `first`: the next row with another start. A row the
  ;; selection drops has an undefined start and ends no run.
  (fun qdb_windowed_aggregate_run_end
       ((var data <ptr i8>) (var width i64) (var selection <ptr u8>) (var first i64) (var rows i64)) -> i64
    (block
      (var start = (call qdb_window_start data width first))
      (var r = (+ first 1))
      (if (== (cast selection i64) 0)
        (block
          (while (< r rows)
            (block
              (if (!= (call qdb_window_start data width r) start)
                (block (return r)))
              (= r (+ r 1))))
          (return rows)))
      (while (< r rows)
        (block
          (if (!= (index selection r) (: 0 u8))
            (block
              (if (!= (call qdb_window_start data width r) start)
                (block (return r)))))
          (= r (+ r 1))))
      (return rows)))

  ;; The rows of [first, end) that `selection` keeps, a run of a closed window, which are late: the
  ;; merges left their partition out of the minimum while it was idle, and it came back below their
  ;; watermark.
  (fun qdb_windowed_aggregate_late ((var selection <ptr u8>) (var first i64) (var end i64)) -> i64
    (block
      (if (== (cast selection i64) 0)
        (block (return (- end first))))
      (var late = 0)
      (var r = first)
      (while (< r end)
        (block
          (if (!= (index selection r) (: 0 u8))
            (block (= late (+ late 1))))
          (= r (+ r 1))))
      (return late)))

  ;; Folds each run of rows of one window into that window's table, and drops the runs of closed
  ;; windows (qdb_windowed_aggregate_late), which the stream's `late` rules as it does the scan's late
  ;; rows. HOP's batches hold one window each, so a row costs one compare with the start of its run.
  ;; The groups the runs add come from the table sizes, and are checked once a batch: the windows
  ;; it touched count until the watermark after it closes them. False when a table operation fails
  ;; or the query does (Failure in the task's counters).
  (fun qdb_windowed_aggregate_fold ((var states <ptr WindowedAggregateState>) (var batch <ptr TRowSet>)) -> bool
    (block
      (var windowed = (index states 0))
      (var columns = (field (index batch 0) Columns))
      (var data = (field (index columns (field windowed Column)) Data))
      (var width = (field windowed Width))
      (var rows = (field (index batch 0) RowCount))
      (var selection = (field (index batch 0) Selection))
      (var late = 0)
      (var groups = (field windowed Groups))
      (var r = 0)
      (if (!= (cast selection i64) 0)
        (block
          (while (&& (< r rows) (== (index selection r) (: 0 u8)))
            (block (= r (+ r 1))))))
      (while (< r rows)
        (block
          (var end = (call qdb_windowed_aggregate_run_end data width selection r rows))
          (var start = (call qdb_window_start data width r))
          (if (< start (field windowed Bound))
            (block (= late (+ late (call qdb_windowed_aggregate_late selection r end))))
            (block
              (var aggregates = (call qdb_windowed_aggregate_window states start (index batch 0)))
              (if (== (cast aggregates i64) 0)
                (block (return #f)))
              (var aggregate = (index aggregates 0))
              (var table = (field aggregate Table))
              (var before = (field (index table 0) Size))
              ;; The table folds the rows from its arg up to RowCount: those of the run.
              (field_assign (index batch 0) RowCount end)
              (var folded = (call (field aggregate Dispatch) (index table 0) (index batch 0) r 1))
              (field_assign (index batch 0) RowCount rows)
              (if (< folded 0)
                (block (return #f)))
              (= groups (+ groups (- (field (index table 0) Size) before)))
              (call qdb_aggregate_observe aggregate)))
          (= r end)))
      (field_assign (index states 0) Groups groups)
      (var params = (field windowed Params))
      (var counters = (field (index params 0) Counters))
      (if (> late 0)
        (block
          (if (== (field windowed Drop) 0)
            (block
              (field_assign (index counters 0) Failure (call qdb_kernel_failure_late_window_row))
              (return #f)))
          (field_assign (index counters 0) LateWindowRows (+ (field (index counters 0) LateWindowRows) late))))
      (if (> groups (field windowed MaxGroups))
        (block
          (field_assign (index counters 0) Failure (call qdb_kernel_failure_window_groups))
          (field_assign (index counters 0) Groups groups)
          (field_assign (index counters 0) MaxGroups (field windowed MaxGroups))
          (field_assign (index counters 0) Bound (field windowed Bound))
          (field_assign (index counters 0) Time (field windowed Time))
          (return #f)))
      (return #t)))

  ;; Fills output with the groups of the next window, Emitted, and frees it. False when the table
  ;; fails to finalize.
  (fun qdb_windowed_aggregate_emit ((var states <ptr WindowedAggregateState>) (var output <ref TRowSet>))
       -> bool
    (block
      (var windowed = (index states 0))
      (var at = (field windowed Emitted))
      (var windows = (field windowed Windows))
      (var aggregates = (field (index windows at) Aggregate))
      (var aggregate = (index aggregates 0))
      (var table = (field aggregate Table))
      (field_assign (index states 0) Groups (- (field windowed Groups) (field (index table 0) Size)))
      ;; Finalize destroys the table, also when it fails: its records are left.
      (var finalized = (call (field aggregate Finalize) (index table 0) output))
      (call qdb_free (cast table <ptr i8>))
      (call qdb_free (cast aggregates <ptr i8>))
      (call qdb_observe_hash_released (field aggregate Id))
      (var free = (field windowed Free))
      (= free [(field windowed FreeCount)] (field aggregate Id))
      (field_assign (index states 0) FreeCount (+ (field windowed FreeCount) 1))
      (field_assign (index states 0) Emitted (+ at 1))
      (return (>= finalized 0))))

  ;; At the end of the input: emits the next window and finishes with the last.
  (fun qdb_windowed_aggregate_end ((var states <ptr WindowedAggregateState>) (var output <ref TRowSet>))
       -> i64
    (block
      (var count = (field (index states 0) Count))
      (if (== (field (index states 0) Emitted) count)
        (block (return (call qdb_kernel_finished))))
      (if (! (call qdb_windowed_aggregate_emit states output))
        (block (return (call qdb_kernel_error))))
      (if (== (field (index states 0) Emitted) count)
        (block (return (call qdb_kernel_finished))))
      (return (call qdb_kernel_has_output))))

  ;; Folds each batch of input 0 into the tables of its windows; at the end of the input emits the
  ;; windows left, one per call. A table operation that fails, or the query, returns ERROR.
  (fun qdb_windowed_aggregate_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var states = (cast state <ptr WindowedAggregateState>))
      (if (== port (call qdb_kernel_no_input))
        (block
          (if (field (index states 0) Ended)
            (block (return (call qdb_windowed_aggregate_end states output))))
          (return (call qdb_kernel_need_input 0))))
      (if (== (cast input i64) 0)
        (block
          (field_assign (index states 0) Ended #t)
          (return (call qdb_windowed_aggregate_end states output))))
      (if (! (call qdb_windowed_aggregate_fold states input))
        (block (return (call qdb_kernel_error))))
      (return (call qdb_kernel_need_input 0))))

  ;; Takes a watermark of input 0 (EKernelFlush): each call emits the next window that starts before
  ;; the bound and answers Output; once none is left it drops the windows that went out and passes
  ;; the bound on, which the query's progress reports (wiki Stream-correctness-plan, stage 6). The
  ;; host calls it only between batches, so no row arrives within a flush.
  (fun qdb_windowed_aggregate_flush
       ((var state <ptr u8>)
        (var port i64)
        (var bound u64)
        (var output <ref TRowSet>)) -> i64
    (block
      (var states = (cast state <ptr WindowedAggregateState>))
      (if (> bound (field (index states 0) Bound))
        (block (field_assign (index states 0) Bound bound)))
      (var windowed = (index states 0))
      (var windows = (field windowed Windows))
      (var next = (field windowed Emitted))
      (if (&& (< next (field windowed Count)) (< (field (index windows next) Start) (field windowed Bound)))
        (block
          (if (! (call qdb_windowed_aggregate_emit states output))
            (block (call qdb_kernel_fail "windowed aggregate: a window failed to finalize")))
          (return (call qdb_kernel_flush_output))))
      (var left = (- (field windowed Count) next))
      (if (> next 0)
        (block
          (var i = 0)
          (while (< i left)
            (block
              (= windows [i] (index windows (+ i next)))
              (= i (+ i 1))))))
      (field_assign (index states 0) Count left)
      (field_assign (index states 0) Emitted 0)
      (return (call qdb_kernel_flush_passed)))))
