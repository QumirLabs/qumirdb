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
  ;;   1 fold the batch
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
    ;; The pass-through project: its stage's state and execute, null without one.
    (ProjectState <ptr u8>)
    (ProjectExecute <fnptr i64 (<ptr u8> i64 <ptr TRowSet> <ref TRowSet>)>)
    (SampleRows i64)
    (MinReduction i64)
    (MaxGroups i64)
    (HashedRows i64)
    ;; The groups of the tables emitted so far.
    (EmittedGroups i64)
    (PassingThrough bool)>)

  (fun qdb_aggregate_create
       ((var params <ptr KernelParams>)
        (var dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
        (var finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)) -> <ptr u8>
    (block
      (var word_size = (call builtin::sizeof (cast 0 <ptr i64>)))
      ;; The table operations expect a zeroed table.
      (var table = (cast (call qdb_alloc_zeroed (call builtin::sizeof (cast 0 <ptr HashTable>))) <ptr HashTable>))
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
  ;; not read it. False when the table cannot be initialized.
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
      (call qdb_aggregate_observe aggregate)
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
            (block (return (call qdb_kernel_error))))))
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
          (if (field (index all i) Empty)
            (block
              (var aggregate = (index aggregates 0))
              (var table = (field aggregate Table))
              (if (== (call (field aggregate Dispatch) (index table 0) batch (field aggregate Id) 7) 0)
                (block (return #f)))
              (call qdb_aggregate_observe aggregate)))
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

  ;; The partial phase of a grouped cascade: a bounded aggregate table that
  ;; reduces one lane's rows before the exchange (Larson, ICDE 2002). Once
  ;; hashing stops paying for itself, its pass-through project turns the rest of
  ;; the rows into single-row partial states, which the final phase merges like
  ;; any other partial output. Without a pass-through it only bounds the table.
  ;;
  ;; Its words (PartialAggregateStageWords): the input rows the table absorbs
  ;; before its reduction is judged, the rows per group below which hashing does
  ;; not pay, the groups at which the table emits its groups and restarts empty,
  ;; the count A of the aggregate's words, the aggregate's words, then the
  ;; pass-through project's words (project.oz).

  ;; project_create and project_execute are the entries of the pass-through
  ;; project's stage, null without one.
  (fun qdb_partial_aggregate_create
       ((var params <ptr KernelParams>)
        (var dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
        (var finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)
        (var project_create <fnptr <ptr u8> (<ptr KernelParams>)>)
        (var project_execute <fnptr i64 (<ptr u8> i64 <ptr TRowSet> <ref TRowSet>)>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var aggregate = (call qdb_aggregate_create (call qdb_aggregate_params params 4)
                         dispatch finalize))
      (var project = (cast 0 <ptr u8>))
      (if (!= (cast project_create i64) 0)
        (block
          (= project (call project_create
                       (call qdb_aggregate_params params (+ 4 (index words 3)))))))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr PartialAggregateState>)))
                         <ptr PartialAggregateState>))
      (= state [0] (: (struct ((Aggregate (cast aggregate <ptr AggregateState>))
                               (ProjectState project)
                               (ProjectExecute project_execute)
                               (SampleRows (index words 0))
                               (MinReduction (index words 1))
                               (MaxGroups (index words 2))
                               (HashedRows 0)
                               (EmittedGroups 0)
                               (PassingThrough #f)))
                      PartialAggregateState))
      (return (cast state <ptr u8>))))

  ;; Emits the groups of the table; the next batch starts a new one.
  (fun qdb_partial_aggregate_flush ((var aggregates <ptr AggregateState>) (var output <ref TRowSet>))
       -> i64
    (block
      (var status = (call qdb_aggregate_execute
                      (cast aggregates <ptr u8>) 0 (cast 0 <ptr TRowSet>) output))
      (if (== status (call qdb_kernel_error))
        (block (return status)))
      (field_assign (index aggregates 0) Phase 0)
      (return (call qdb_kernel_need_input 0))))

  ;; Folds each batch of input 0 into the table as the aggregate stage does,
  ;; emitting the table early when it reaches MaxGroups, or for good when its
  ;; reduction falls below MinReduction: the project then takes the rest.
  (fun qdb_partial_aggregate_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var partials = (cast state <ptr PartialAggregateState>))
      (var partial = (index partials 0))
      (if (field partial PassingThrough)
        (block
          (return (call (field partial ProjectExecute) (field partial ProjectState) port input output))))
      (var aggregates = (field partial Aggregate))
      (var status = (call qdb_aggregate_execute (cast aggregates <ptr u8>) port input output))
      ;; Only a folded batch moves the policy.
      (if (== port (call qdb_kernel_no_input))
        (block (return status)))
      (if (|| (== (cast input i64) 0) (!= status (call qdb_kernel_need_input 0)))
        (block (return status)))
      (var table = (field (index aggregates 0) Table))
      (var groups = (field (index table 0) Size))
      (var rows = (+ (field partial HashedRows) (field (index input 0) RowCount)))
      (field_assign (index partials 0) HashedRows rows)
      ;; The reduction counts every group the lane produced, emitted or held: a
      ;; table that is emptied often has not reduced its rows.
      (if (&& (!= (cast (field partial ProjectExecute) i64) 0) (>= rows (field partial SampleRows)))
        (block
          (if (< (// rows (field partial MinReduction)) (+ (field partial EmittedGroups) groups))
            (block
              (field_assign (index partials 0) PassingThrough #t)
              (return (call qdb_partial_aggregate_flush aggregates output))))))
      (if (>= groups (field partial MaxGroups))
        (block
          (field_assign (index partials 0) EmittedGroups (+ (field partial EmittedGroups) groups))
          (return (call qdb_partial_aggregate_flush aggregates output))))
      (return status))))
