(block
  (use qumirdb)

  ;; An operator on the kernel ABI (#298): qdb_<op>_create takes the KernelParams
  ;; and the fnptrs of the query's entry points (slots, named after their role:
  ;; Entry, Build, Probe...) and lays out a private state in the query heap;
  ;; qdb_<op>_execute is the status loop over it. The generated <op>_create and
  ;; <op>_execute only forward to them.

  ;; The filter stage. Its words (KernelParams.Words):
  ;; the number of kept input columns, -1 to keep all of them, then their
  ;; indices.
  ;;
  ;; An output is a view over its input: the input's columns, possibly narrowed,
  ;; and a selection of its own. Its owner record holds the selection, the
  ;; narrowed columns and the input it takes (qdb_rowset_take).

  ;; The state: the params and the query's entry point, which fills the
  ;; selection of a batch.
  (type FilterState <struct
    (Params <ptr KernelParams>)
    (Entry <fnptr void (<ref TRowSet> <ptr u8> <ptr i8> <ptr <ptr i8>>)>)>)

  (fun qdb_filter_create
       ((var params <ptr KernelParams>)
        (var entry <fnptr void (<ref TRowSet> <ptr u8> <ptr i8> <ptr <ptr i8>>)>)) -> <ptr u8>
    (block
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr FilterState>)))
                         <ptr FilterState>))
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
      (var columns = (field (index input 0) Columns))
      (var selection = (cast (call qdb_alloc n) <ptr u8>))
      (call qdb_rowset_init output columns (field (index input 0) ColumnCount) n selection
        buffers 1)
      (call qdb_rowset_own output 0 (cast selection <ptr i8>))
      (field_assign output Hash (field (index input 0) Hash))
      (if (>= kept 0)
        (block
          (var narrowed =
            (cast (call qdb_alloc (* (+ kept 1) (call builtin::sizeof (cast 0 <ptr TColumn>))))
                  <ptr TColumn>))
          (var i = 0)
          (while (< i kept)
            (block
              (= narrowed [i] (index columns (index words (+ i 1))))
              (= i (+ i 1))))
          (call qdb_rowset_own output 1 (cast narrowed <ptr i8>))
          (field_assign output Columns narrowed)
          (field_assign output ColumnCount kept)))
      (call (field filter Entry) (index input 0) selection
        (field (index params 0) Strings) (field (index params 0) Regexes))
      ;; ERROR (-1) is not returned yet: a row that fails throws through the entry
      ;; point. Its status will be returned here.

      ;; The view takes its input once the entry point has run.
      (call qdb_rowset_take output (index input 0))
      (return (call qdb_kernel_need_input 0)))))
