(block
  (use qumirdb)

  ;; The project stage on the kernel ABI (#298); see filter.oz for the convention.
  ;; Its words (KernelParams.Words, ProjectStageWords in qdb/exec/plan_data.h):
  ;;   [0] 1 to evaluate only the rows the input selects, as dict-decode does
  ;;   [1] the number of output columns C
  ;;   [2] the number of computed columns K
  ;;   [3, 3 + C) per output column: an input column index, or -(k + 1) for
  ;;       computed column k
  ;;   then per computed column k: its width in bytes and its flags
  ;;       (1 string, 2 nullable).
  ;;
  ;; The output keeps the input's columns that pass through and owns the buffers
  ;; of the computed ones and the input it takes (qdb_rowset_take).

  ;; The state: the query's entry point, which fills the buffers of the computed
  ;; columns for a batch, and the stage's words decoded once by create.
  (type ProjectState <struct
    (Entry <fnptr void (<ref TRowSet> <ptr <ptr u8>> <ptr i8> <ptr <ptr i8>> <ptr u8>)>)
    (Strings <ptr i8>)
    (Regexes <ptr <ptr i8>>)
    (SelectedOnly i64)
    (Columns i64)
    (Computed i64)
    (Buffers i64)
    (Sources <ptr i64>)
    (Widths <ptr i64>)
    (Flags <ptr i64>)>)

  (fun qdb_project_create
       ((var params <ptr KernelParams>)
        (var entry <fnptr void (<ref TRowSet> <ptr <ptr u8>> <ptr i8> <ptr <ptr i8>> <ptr u8>)>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var column_count = (index words 1))
      (var computed_count = (index words 2))
      (var computed_words = (+ 3 column_count))
      (var sources = (cast (call qdb_alloc (* (+ column_count 1) 8)) <ptr i64>))
      (var widths = (cast (call qdb_alloc (* (+ computed_count 1) 8)) <ptr i64>))
      (var flags = (cast (call qdb_alloc (* (+ computed_count 1) 8)) <ptr i64>))
      (var i = 0)
      (while (< i column_count)
        (block
          (= sources [i] (index words (+ 3 i)))
          (= i (+ i 1))))
      ;; The buffers the output owns: the columns, then per computed column its
      ;; data, a string's offsets and a nullable column's mask.
      (var buffers = 0)
      (var k = 0)
      (while (< k computed_count)
        (block
          (= widths [k] (index words (+ computed_words (* k 2))))
          (= flags [k] (index words (+ computed_words (+ (* k 2) 1))))
          (= buffers (+ buffers 1))
          (if (!= (& (index flags k) 1) 0)
            (block (= buffers (+ buffers 1))))
          (if (!= (& (index flags k) 2) 0)
            (block (= buffers (+ buffers 1))))
          (= k (+ k 1))))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr ProjectState>)))
                         <ptr ProjectState>))
      (= state [0]
        (: (struct ((Entry entry)
                    (Strings (field (index params 0) Strings))
                    (Regexes (field (index params 0) Regexes))
                    (SelectedOnly (index words 0))
                    (Columns column_count)
                    (Computed computed_count)
                    (Buffers buffers)
                    (Sources sources)
                    (Widths widths)
                    (Flags flags)))
           ProjectState))
      (return (cast state <ptr u8>))))

  ;; Zeroed bytes: a row the entry point skips keeps its value empty.
  (fun qdb_project_alloc_zeroed ((var bytes i64)) -> <ptr i8>
    (block
      (var words = (>> (+ bytes 7) 3))
      (var memory = (cast (call qdb_alloc (* words 8)) <ptr i64>))
      (var i = 0)
      (while (< i words)
        (block
          (= memory [i] 0)
          (= i (+ i 1))))
      (return (cast memory <ptr i8>))))

  (fun qdb_project_set_column
       ((var column <ref TColumn>)
        (var data <ptr i8>)
        (var mask <ptr u8>)
        (var offsets <ptr i64>)
        (var offset_width u8))
    (block
      (field_assign column Data data)
      (field_assign column DataBitOffset (: 0 i32))
      (field_assign column Mask mask)
      (field_assign column MaskBitOffset (: 0 i32))
      (field_assign column Offsets offsets)
      (field_assign column OffsetWidth offset_width)
      (field_assign column Dictionary (cast 0 <ptr StringDictionary>))))

  ;; Fills output with the projection of each batch of input 0 and finishes at
  ;; the end of the input.
  (fun qdb_project_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      ;; The call without input asks for the next output: the project keeps none.
      (if (== port (call qdb_kernel_no_input))
        (block (return (call qdb_kernel_need_input 0))))
      ;; A null input ends its port.
      (if (== (cast input i64) 0)
        (block (return (call qdb_kernel_finished))))
      (var n = (field (index input 0) RowCount))
      (var projects = (cast state <ptr ProjectState>))
      (var project = (index projects 0))
      (var strings = (field project Strings))
      (var regexes = (field project Regexes))
      (var selected_only = (field project SelectedOnly))
      (var column_count = (field project Columns))
      (var computed_count = (field project Computed))
      (var sources = (field project Sources))
      (var widths = (field project Widths))
      (var flags = (field project Flags))
      (var selection = (field (index input 0) Selection))

      (var out_columns = (call qdb_rowset_begin output column_count n (field project Buffers) 1))
      (field_assign output Selection selection)
      (var slot = 1)

      ;; The buffers the entry point fills: data at [k], masks at [K + k]; the
      ;; offsets of the strings come at [2K + k] below.
      (var out = (cast (call qdb_project_alloc_zeroed
                         (* (+ (* computed_count 3) 1)
                            (call builtin::sizeof (cast 0 <ptr <ptr u8>>))))
                       <ptr <ptr u8>>))
      (var k = 0)
      (while (< k computed_count)
        (block
          (var data = (call qdb_project_alloc_zeroed (* n (index widths k))))
          (= out [k] (cast data <ptr u8>))
          ;; A string's views are scratch: its bytes are copied below.
          (if (== (& (index flags k) 1) 0)
            (block
              (call qdb_rowset_own output slot data)
              (= slot (+ slot 1))))
          (if (!= (& (index flags k) 2) 0)
            (block
              (var mask = (call qdb_project_alloc_zeroed (call qdb_mask_bytes n)))
              (= out [(+ computed_count k)] (cast mask <ptr u8>))
              (call qdb_rowset_own output slot (cast mask <ptr i8>))
              (= slot (+ slot 1))))
          (= k (+ k 1))))

      (if (> computed_count 0)
        (block
          (var entry_selection = (cast 0 <ptr u8>))
          (if (!= selected_only 0)
            (block (= entry_selection selection)))
          ;; The entry point also evaluates rows the input rejects: their errors are
          ;; deferred, and raised only if a selected row fails, by evaluating again.
          (var saved = (call qdb_row_errors_begin))
          (call (field project Entry) (index input 0) out strings regexes entry_selection)
          (if (!= (call qdb_row_errors_end saved) 0)
            (block
              (call (field project Entry) (index input 0) out strings regexes selection)))

          ;; A string column: the views the entry point wrote become offsets and bytes.
          (= k 0)
          (while (< k computed_count)
            (block
              (if (!= (& (index flags k) 1) 0)
                (block
                  (var views = (cast (index out k) <ptr StringView>))
                  (var offsets = (cast (call qdb_alloc (* (+ n 1) 8)) <ptr i64>))
                  (var total = 0)
                  (var r = 0)
                  (while (< r n)
                    (block
                      (= offsets [r] total)
                      (= total (+ total (field (index views r) Size)))
                      (= r (+ r 1))))
                  (= offsets [n] total)
                  (var bytes = (cast (call qdb_alloc (+ total 1)) <ptr u8>))
                  (= r 0)
                  (while (< r n)
                    (block
                      (var size = (field (index views r) Size))
                      (var source = (field (index views r) Data))
                      (var at = (index offsets r))
                      (var b = 0)
                      (while (< b size)
                        (block
                          (= bytes [(+ at b)] (index source b))
                          (= b (+ b 1))))
                      (= r (+ r 1))))
                  (call qdb_free (cast (index out k) <ptr i8>))
                  (= out [k] bytes)
                  (= out [(+ (* computed_count 2) k)] (cast offsets <ptr u8>))
                  (call qdb_rowset_own output slot (cast offsets <ptr i8>))
                  (call qdb_rowset_own output (+ slot 1) (cast bytes <ptr i8>))
                  (= slot (+ slot 2))))
              (= k (+ k 1))))
          (call qdb_string_arena_reset strings)))

      (var input_columns = (field (index input 0) Columns))
      (var i = 0)
      (while (< i column_count)
        (block
          (var spec = (index sources i))
          (if (>= spec 0)
            (block
              (= out_columns [i] (index input_columns spec)))
            (block
              (var c = (- (- 0 spec) 1))
              (var c_flags = (index flags c))
              (var mask = (cast 0 <ptr u8>))
              (if (!= (& c_flags 2) 0)
                (block (= mask (index out (+ computed_count c)))))
              (var offsets = (cast 0 <ptr i64>))
              (var offset_width = (: 0 u8))
              (if (!= (& c_flags 1) 0)
                (block
                  (= offsets (cast (index out (+ (* computed_count 2) c)) <ptr i64>))
                  (= offset_width (: 8 u8))))
              (call qdb_project_set_column (index out_columns i)
                (cast (index out c) <ptr i8>) mask offsets offset_width)))
          (= i (+ i 1))))
      (call qdb_free (cast out <ptr i8>))

      ;; The output takes its input.
      (call qdb_rowset_take output (index input 0))
      (return (call qdb_kernel_need_input 0)))))
