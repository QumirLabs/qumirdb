(block
  (use qumirdb)

  ;; An operator on the kernel ABI (#298): kernel/state/<op>.oz exports
  ;; qdb_<op>_create, which takes the kernel's params and the fnptrs of the
  ;; query's per-batch entry points, its slots, and lays its state out privately
  ;; in qdb_alloc memory, reclaimed with the query; and qdb_<op>_execute, the
  ;; status loop over that state. The generated <op>_create and <op>_execute
  ;; only forward to them. The params (KernelParams) are the parameters the host
  ;; creates every kernel with: the query's regex handles, the task's string
  ;; arena to allocate strings in, the stage's words; one instance per task,
  ;; fixed between calls. A slot is named after its entry's role: Entry for the
  ;; one entry of the filter, Build, Probe and so on for an operator with several.

  ;; The filter stage. Its words (KernelParams.Words):
  ;; the number of kept input columns, -1 to keep all of them, then their
  ;; indices.
  ;;
  ;; An output is a view over its input: the input's columns, possibly narrowed,
  ;; and a selection of its own. Its owner record (TRowSet.Private) holds the
  ;; count of buffers to free, the buffers, the count of taken inputs and the
  ;; inputs; the host's DestroyKernelOwnedRowSet frees and releases them.

  ;; The state: the params and the query's entry point, which fills the
  ;; selection of a batch.
  (type FilterState <struct
    (Params <ptr KernelParams>)
    (Entry <fnptr void (<ref TRowSet> <ptr u8> <ptr i8> <ptr <ptr i8>>)>)>)

  ;; The native size of FilterState, which holds it on every target: oz has no sizeof.
  (fun qdb_filter_state_size () -> i64 (block (return 16)))

  (fun qdb_filter_create
       ((var params <ptr KernelParams>)
        (var entry <fnptr void (<ref TRowSet> <ptr u8> <ptr i8> <ptr <ptr i8>>)>)) -> <ptr u8>
    (block
      (var state = (cast (call qdb_alloc (call qdb_filter_state_size)) <ptr FilterState>))
      (= state [0] (: (struct ((Params params) (Entry entry))) FilterState))
      (return (cast state <ptr u8>))))

  ;; Fills output with a view over each batch of input 0, runs the entry point
  ;; over it and finishes at the end of the input.
  (fun qdb_filter_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      ;; The call without input asks for the next output: the filter keeps none.
      (if (== port (call qdb_kernel_no_input))
        (block (return (call qdb_kernel_need_input 0))))
      ;; A null input ends its port.
      (if (== (cast input i64) 0)
        (block (return (call qdb_kernel_finished))))
      (var n = (field (index input 0) RowCount))
      (field_assign output RowCount 0)
      (if (== n 0)
        (block (return (call qdb_kernel_need_input 0))))
      (var filters = (cast state <ptr FilterState>))
      (var filter = (index filters 0))
      (var params = (field filter Params))
      (var words = (field (index params 0) Words))
      (var kept = (index words 0))
      (var buffers = 1)
      (if (>= kept 0)
        (block (= buffers 2)))
      ;; The buffers, then the count of taken inputs and the input.
      (var owners = (cast (call qdb_alloc (* (+ buffers 3) 8)) <ptr i64>))
      (var selection = (cast (call qdb_alloc n) <ptr u8>))
      (= owners [0] buffers)
      (= owners [1] (cast selection i64))
      (var columns = (field (index input 0) Columns))
      (var column_count = (field (index input 0) ColumnCount))
      (if (>= kept 0)
        (block
          (var narrowed = (cast (call qdb_alloc (* (+ kept 1) (call qdb_column_size))) <ptr TColumn>))
          (var i = 0)
          (while (< i kept)
            (block
              (= narrowed [i] (index columns (index words (+ i 1))))
              (= i (+ i 1))))
          (= owners [2] (cast narrowed i64))
          (= columns narrowed)
          (= column_count kept)))
      (field_assign output Columns columns)
      (field_assign output ColumnCount column_count)
      (field_assign output RowCount n)
      (field_assign output Selection selection)
      (field_assign output Hash (field (index input 0) Hash))
      (field_assign output Destroy (cast 0 <ptr i64>))
      (field_assign output Private owners)
      (field_assign output RefCount 1)
      (call (field filter Entry) (index input 0) selection
        (field (index params 0) Strings) (field (index params 0) Regexes))
      ;; ERROR (-1) is not returned yet: a row that fails throws through the entry
      ;; point. Its status will be returned here.

      ;; The view takes its input once the entry point has run: the host's
      ;; release of input becomes a no-op.
      (var taken = (cast (call qdb_alloc (call qdb_rowset_size)) <ptr TRowSet>))
      (= taken [0] (index input 0))
      (field_assign (index input 0) Destroy (cast 0 <ptr i64>))
      (= owners [(+ buffers 1)] 1)
      (= owners [(+ buffers 2)] (cast taken i64))
      (return (call qdb_kernel_need_input 0)))))
