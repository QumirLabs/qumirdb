(block
  (use qumirdb)

  ;; An operator on the kernel ABI (#298): qdb_<op>_create takes the KernelParams
  ;; and the fnptrs of the query's entry points (slots) and lays out a private
  ;; state in the query heap; qdb_<op>_execute is the status loop over it, and
  ;; qdb_<op>_flush takes a watermark. The generated <op>_create, <op>_execute and
  ;; <op>_flush only forward to them; the flush of a stage that takes no watermark
  ;; fails instead.

  ;; A pipeline: the streaming operators of one task, filters and projects (the
  ;; steps), then a sink, compiled into one kernel (Neumann, PVLDB 4(9) 2011).
  ;; The sink is an aggregate, or the output: the rows no aggregate takes. A
  ;; batch goes through the pipeline in windows: a window passes every step and
  ;; the sink before the next one starts, and the steps reuse their buffers, so
  ;; the rows a step writes are still in cache when the next one reads them
  ;; (Menon et al., PVLDB 11(1) 2017). The output appends the rows each window
  ;; selects to the buffers of its batch, which leaves the task once its last
  ;; window is done.
  ;;
  ;; Its words (PipelineStageWords, qdb/exec/plan_data.h): the rows of a window,
  ;; the count C of input columns and their layout codes
  ;; (a width in bytes, 0 for a bitmap, -1 for a string), the count O of output
  ;; columns and their codes, the count of parts, then per part the count of its
  ;; words and its words. The parts are the steps, the aggregate, and the steps
  ;; that take its place once it hands rows through (a partial aggregate).

  ;; A step whose expressions read dictionary tables (#790) fills them by its
  ;; Prepare function when an input batch starts, once for all of its windows:
  ;; a table holds the predicate of every entry of the batch's dictionary.
  ;; Prepare is null for a step without tables.

  ;; A filter step: the query's entry point fills the selection of a view and
  ;; returns the rows it keeps. Its words: the count of kept input columns, -1
  ;; to keep all of them, then their indices. The selection and the kept columns
  ;; are buffers of the step.
  (type FilterStep <struct
    (Entry <fnptr i64 (<ref TRowSet> <ptr u8> <ptr i8> <ptr <ptr i8>> <ptr <ptr u8>>)>)
    (Prepare <fnptr void (<ref TRowSet> <ptr i8> <ptr <ptr i8>> <ptr <ptr u8>>)>)
    (Tables <ptr <ptr u8>>)
    (Strings <ptr i8>)
    (Regexes <ptr <ptr i8>>)
    (Kept i64)
    (Indices <ptr i64>)
    (Selection <ptr u8>)
    (Columns <ptr TColumn>)>)

  ;; A project step: the query's entry point fills the buffers of the computed
  ;; columns. Its words:
  ;;   [0] the number of output columns C
  ;;   [1] the number of computed columns K
  ;;   [2, 2 + C) per output column: an input column index, or -(k + 1) for
  ;;       computed column k
  ;;   then per computed column k: its width in bytes and its flags
  ;;       (1 string, 2 nullable).
  ;; Out holds the buffers the entry point fills, data at [k] and masks at
  ;; [K + k], and the offsets of the strings at [2K + k]; they stay with the
  ;; step, Bytes holding the capacity of a string's bytes at [k].
  (type ProjectStep <struct
    (Entry <fnptr void (<ref TRowSet> <ptr <ptr u8>> <ptr i8> <ptr <ptr i8>> <ptr u8> <ptr <ptr u8>>)>)
    (Prepare <fnptr void (<ref TRowSet> <ptr i8> <ptr <ptr i8>> <ptr <ptr u8>>)>)
    (Tables <ptr <ptr u8>>)
    (Strings <ptr i8>)
    (Regexes <ptr <ptr i8>>)
    (ColumnCount i64)
    (Computed i64)
    (Sources <ptr i64>)
    (Widths <ptr i64>)
    (Flags <ptr i64>)
    (Out <ptr <ptr u8>>)
    (Bytes <ptr i64>)
    (Columns <ptr TColumn>)>)

  ;; Kind 0 is a filter step, 1 a project step.
  (type PipelineStep <struct (Kind i64) (State <ptr u8>)>)

  ;; The output's rows of the batch going through: the rows its windows
  ;; selected, packed into buffers of the batch's row count. Columns is null
  ;; until a window appends rows. Hash holds the rows' hashes while every window
  ;; came with them.
  (type PipelineOutput <struct
    (Count i64)
    (Layouts <ptr i64>)
    (Rows i64)
    (Columns <ptr TColumn>)
    ;; Per string column, the capacity of its bytes.
    (Bytes <ptr i64>)
    (Hash <ptr u64>)>)

  (type PipelineState <struct
    (Params <ptr KernelParams>)
    (Window i64)
    ;; Whether the steps, and the tail, have yet to see the rows of the batch:
    ;; their Prepare runs then.
    (Fresh bool)
    (TailFresh bool)
    (Output <ptr PipelineOutput>)
    (InputColumns i64)
    (Layouts <ptr i64>)
    ;; The word offset of each part, and the parts create has taken.
    (Parts <ptr i64>)
    (NextPart i64)
    (Steps <ptr PipelineStep>)
    (StepCount i64)
    (Tail <ptr PipelineStep>)
    (TailCount i64)
    (Sink <ptr u8>)
    (SinkExecute <fnptr i64 (<ptr u8> i64 <ptr TRowSet> <ref TRowSet>)>)
    (SinkFlush <fnptr i64 (<ptr u8> i64 u64 <ref TRowSet>)>)
    ;; Whether the sink hands its rows through: null for a sink that never does.
    (SinkPassing <fnptr bool (<ptr u8>)>)
    ;; The rows the steps see: a window of the batch.
    (View <ptr TRowSet>)
    (ViewColumns <ptr TColumn>)
    ;; The batch whose windows an output interrupted, and its next window.
    (Kept <ptr TRowSet>)
    (Next i64)>)

  (fun qdb_pipeline_create ((var params <ptr KernelParams>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var columns = (index words 1))
      (var at = (+ 2 columns))
      (var output_count = (index words at))
      ;; A copy of the layout codes: the kernel reads its words at create only.
      (var layouts = (cast (call qdb_alloc (* (+ (+ columns output_count) 1) 8)) <ptr i64>))
      (var input_copied = (call builtin::memcpy (cast layouts <ptr u8>)
                            (cast (+ (cast words i64) 16) <ptr u8>) (* columns 8)))
      (var output_layouts = (cast (+ (cast layouts i64) (* columns 8)) <ptr i64>))
      (var output_copied = (call builtin::memcpy (cast output_layouts <ptr u8>)
                             (cast (+ (cast words i64) (* (+ at 1) 8)) <ptr u8>) (* output_count 8)))
      (= at (+ (+ at 1) output_count))
      (var part_count = (index words at))
      (var parts = (cast (call qdb_alloc (* (+ part_count 1) 8)) <ptr i64>))
      (= at (+ at 1))
      (var k = 0)
      (while (< k part_count)
        (block
          (= parts [k] (+ at 1))
          (= at (+ (+ at 1) (index words at)))
          (= k (+ k 1))))
      (var allocated = columns)
      (if (< allocated 1)
        (block (= allocated 1)))
      (var step_bytes = (call builtin::sizeof (cast 0 <ptr PipelineStep>)))
      (var output = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr PipelineOutput>)))
                          <ptr PipelineOutput>))
      (= output [0] (: (struct (
        (Count output_count)
        (Layouts output_layouts)
        (Rows 0)
        (Columns (cast 0 <ptr TColumn>))
        (Bytes (cast (call qdb_alloc_zeroed (* (+ output_count 1) 8)) <ptr i64>))
        (Hash (cast 0 <ptr u64>)))) PipelineOutput))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr PipelineState>)))
                         <ptr PipelineState>))
      (= state [0] (: (struct (
        (Params params)
        (Window (index words 0))
        (Fresh #f)
        (TailFresh #f)
        (Output output)
        (InputColumns columns)
        (Layouts layouts)
        (Parts parts)
        (NextPart 0)
        (Steps (cast (call qdb_alloc (* (+ part_count 1) step_bytes)) <ptr PipelineStep>))
        (StepCount 0)
        (Tail (cast (call qdb_alloc (* (+ part_count 1) step_bytes)) <ptr PipelineStep>))
        (TailCount 0)
        (Sink (cast 0 <ptr u8>))
        (SinkExecute (cast 0 <fnptr i64 (<ptr u8> i64 <ptr TRowSet> <ref TRowSet>)>))
        (SinkFlush (cast 0 <fnptr i64 (<ptr u8> i64 u64 <ref TRowSet>)>))
        (SinkPassing (cast 0 <fnptr bool (<ptr u8>)>))
        (View (cast (call qdb_alloc_zeroed (call builtin::sizeof (cast 0 <ptr TRowSet>))) <ptr TRowSet>))
        (ViewColumns
          (cast (call qdb_alloc (* allocated (call builtin::sizeof (cast 0 <ptr TColumn>)))) <ptr TColumn>))
        (Kept (cast 0 <ptr TRowSet>))
        (Next 0))) PipelineState))
      (return (cast state <ptr u8>))))

  ;; The params of the next part of the pipeline's words.
  (fun qdb_pipeline_part ((var pipeline <ptr u8>)) -> <ptr KernelParams>
    (block
      (var states = (cast pipeline <ptr PipelineState>))
      (var state = (index states 0))
      (var params = (field state Params))
      (var part = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr KernelParams>)))
                        <ptr KernelParams>))
      (= part [0] (index params 0))
      (var parts = (field state Parts))
      (var offset = (index parts (field state NextPart)))
      (field_assign (index part 0) Words
        (cast (+ (cast (field (index params 0) Words) i64) (* offset 8)) <ptr i64>))
      (field_assign (index states 0) NextPart (+ (field state NextPart) 1))
      (return part)))

  ;; Appends a step to the steps, or to the tail once the sink is set.
  (fun qdb_pipeline_add ((var pipeline <ptr u8>) (var kind i64) (var step <ptr u8>))
    (block
      (var states = (cast pipeline <ptr PipelineState>))
      (var state = (index states 0))
      (var added = (: (struct ((Kind kind) (State step))) PipelineStep))
      (if (== (cast (field state Sink) i64) 0)
        (block
          (var steps = (field state Steps))
          (= steps [(field state StepCount)] added)
          (field_assign (index states 0) StepCount (+ (field state StepCount) 1)))
        (block
          (var tail = (field state Tail))
          (= tail [(field state TailCount)] added)
          (field_assign (index states 0) TailCount (+ (field state TailCount) 1))))))

  (fun qdb_pipeline_filter
       ((var pipeline <ptr u8>)
        (var entry <fnptr i64 (<ref TRowSet> <ptr u8> <ptr i8> <ptr <ptr i8>> <ptr <ptr u8>>)>)
        (var prepare <fnptr void (<ref TRowSet> <ptr i8> <ptr <ptr i8>> <ptr <ptr u8>>)>)
        (var tables i64))
    (block
      (var params = (call qdb_pipeline_part pipeline))
      (var words = (field (index params 0) Words))
      (var kept = (index words 0))
      (var indices = (cast 0 <ptr i64>))
      (if (> kept 0)
        (block
          (= indices (cast (call qdb_alloc (* kept 8)) <ptr i64>))
          (var i = 0)
          (while (< i kept)
            (block
              (= indices [i] (index words (+ i 1)))
              (= i (+ i 1))))))
      (var step = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr FilterStep>))) <ptr FilterStep>))
      (= step [0]
        (: (struct ((Entry entry)
                    (Prepare prepare)
                    (Tables (cast (call qdb_alloc_zeroed (* (+ tables 1) 8)) <ptr <ptr u8>>))
                    (Strings (field (index params 0) Strings))
                    (Regexes (field (index params 0) Regexes))
                    (Kept kept)
                    (Indices indices)
                    (Selection (cast 0 <ptr u8>))
                    (Columns (cast 0 <ptr TColumn>))))
           FilterStep))
      (call qdb_pipeline_add pipeline 0 (cast step <ptr u8>))))

  (fun qdb_pipeline_project
       ((var pipeline <ptr u8>)
        (var entry <fnptr void (<ref TRowSet> <ptr <ptr u8>> <ptr i8> <ptr <ptr i8>> <ptr u8> <ptr <ptr u8>>)>)
        (var prepare <fnptr void (<ref TRowSet> <ptr i8> <ptr <ptr i8>> <ptr <ptr u8>>)>)
        (var tables i64))
    (block
      (var params = (call qdb_pipeline_part pipeline))
      (var words = (field (index params 0) Words))
      (var column_count = (index words 0))
      (var computed_count = (index words 1))
      (var computed_words = (+ 2 column_count))
      (var sources = (cast (call qdb_alloc (* (+ column_count 1) 8)) <ptr i64>))
      (var widths = (cast (call qdb_alloc (* (+ computed_count 1) 8)) <ptr i64>))
      (var flags = (cast (call qdb_alloc (* (+ computed_count 1) 8)) <ptr i64>))
      (var i = 0)
      (while (< i column_count)
        (block
          (= sources [i] (index words (+ 2 i)))
          (= i (+ i 1))))
      (var k = 0)
      (while (< k computed_count)
        (block
          (= widths [k] (index words (+ computed_words (* k 2))))
          (= flags [k] (index words (+ computed_words (+ (* k 2) 1))))
          (= k (+ k 1))))
      (var step = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr ProjectStep>))) <ptr ProjectStep>))
      (= step [0]
        (: (struct ((Entry entry)
                    (Prepare prepare)
                    (Tables (cast (call qdb_alloc_zeroed (* (+ tables 1) 8)) <ptr <ptr u8>>))
                    (Strings (field (index params 0) Strings))
                    (Regexes (field (index params 0) Regexes))
                    (ColumnCount column_count)
                    (Computed computed_count)
                    (Sources sources)
                    (Widths widths)
                    (Flags flags)
                    (Out (cast 0 <ptr <ptr u8>>))
                    (Bytes (cast 0 <ptr i64>))
                    (Columns (cast 0 <ptr TColumn>))))
           ProjectStep))
      (call qdb_pipeline_add pipeline 1 (cast step <ptr u8>))))

  ;; Sets the sink; the steps added after it make the tail.
  (fun qdb_pipeline_sink
       ((var pipeline <ptr u8>)
        (var sink <ptr u8>)
        (var execute <fnptr i64 (<ptr u8> i64 <ptr TRowSet> <ref TRowSet>)>)
        (var flush <fnptr i64 (<ptr u8> i64 u64 <ref TRowSet>)>)
        (var passing <fnptr bool (<ptr u8>)>))
    (block
      (var states = (cast pipeline <ptr PipelineState>))
      (field_assign (index states 0) Sink sink)
      (field_assign (index states 0) SinkExecute execute)
      (field_assign (index states 0) SinkFlush flush)
      (field_assign (index states 0) SinkPassing passing)))

  ;; Returns the rows the view selects after the step, whose buffers hold
  ;; `capacity` rows. `fresh`: the view starts an input batch.
  (fun qdb_filter_step
       ((var step <ptr FilterStep>)
        (var view <ref TRowSet>)
        (var capacity i64)
        (var fresh bool)) -> i64
    (block
      (var filter = (index step 0))
      (if (&& fresh (!= (cast (field filter Prepare) i64) 0))
        (block (call (field filter Prepare) view (field filter Strings) (field filter Regexes) (field filter Tables))))
      (var kept = (field filter Kept))
      (var selection = (field filter Selection))
      (if (== (cast selection i64) 0)
        (block
          (= selection (cast (call qdb_alloc capacity) <ptr u8>))
          (field_assign (index step 0) Selection selection)))
      ;; The entry point writes every row: 0 for the rows the view rejects.
      (var selected = (call (field filter Entry) view selection (field filter Strings) (field filter Regexes)
                        (field filter Tables)))
      (if (>= kept 0)
        (block
          (var columns = (field view Columns))
          (var narrowed = (field filter Columns))
          (if (== (cast narrowed i64) 0)
            (block
              (= narrowed (cast (call qdb_alloc (* (+ kept 1) (call builtin::sizeof (cast 0 <ptr TColumn>))))
                                <ptr TColumn>))
              (field_assign (index step 0) Columns narrowed)))
          (var indices = (field filter Indices))
          (var i = 0)
          (while (< i kept)
            (block
              (= narrowed [i] (index columns (index indices i)))
              (= i (+ i 1))))
          (field_assign view Columns narrowed)
          (field_assign view ColumnCount kept)))
      (field_assign view Selection selection)
      (return selected)))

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

  ;; The buffers of a project step for `rows` rows, allocated at its first window.
  (fun qdb_project_buffers ((var step <ptr ProjectStep>) (var rows i64)) -> <ptr <ptr u8>>
    (block
      (var project = (index step 0))
      (if (!= (cast (field project Out) i64) 0)
        (block (return (field project Out))))
      (var computed_count = (field project Computed))
      (var widths = (field project Widths))
      (var flags = (field project Flags))
      (var out = (cast (call qdb_alloc_zeroed (* (+ (* computed_count 4) 1) 8)) <ptr <ptr u8>>))
      (var k = 0)
      (while (< k computed_count)
        (block
          ;; The slot and mask bit of a row the selection drops hold undefined
          ;; bits, which no consumer reads (TRowSet::Selection).
          (= out [k] (cast (call qdb_alloc (* rows (index widths k))) <ptr u8>))
          (if (!= (& (index flags k) 2) 0)
            (block
              (= out [(+ computed_count k)] (cast (call qdb_alloc (call qdb_mask_bytes rows)) <ptr u8>))))
          (if (!= (& (index flags k) 1) 0)
            (block
              (= out [(+ (* computed_count 2) k)] (cast (call qdb_alloc (* (+ rows 1) 8)) <ptr u8>))))
          (= k (+ k 1))))
      (field_assign (index step 0) Out out)
      (field_assign (index step 0) Bytes (cast (call qdb_alloc_zeroed (* (+ computed_count 1) 8)) <ptr i64>))
      (field_assign (index step 0) Columns
        (cast (call qdb_alloc
                (* (+ (field project ColumnCount) 1) (call builtin::sizeof (cast 0 <ptr TColumn>))))
              <ptr TColumn>))
      (return out)))

  ;; Copies the strings of computed column k, the views the entry point wrote at
  ;; out[k], into offsets at out[2K + k] and bytes at out[3K + k]; a row the
  ;; selection drops is empty.
  (fun qdb_project_strings
       ((var step <ptr ProjectStep>)
        (var out <ptr <ptr u8>>)
        (var k i64)
        (var n i64)
        (var selection <ptr u8>))
    (block
      (var project = (index step 0))
      (var computed_count = (field project Computed))
      (var views = (cast (index out k) <ptr StringView>))
      (var offsets = (cast (index out (+ (* computed_count 2) k)) <ptr i64>))
      (var all = (== (cast selection i64) 0))
      (var total = 0)
      (var r = 0)
      (while (< r n)
        (block
          (= offsets [r] total)
          (if (|| all (!= (index selection r) (: 0 u8)))
            (block (= total (+ total (field (index views r) Size)))))
          (= r (+ r 1))))
      (= offsets [n] total)
      (var at = (+ (* computed_count 3) k))
      (var capacities = (field project Bytes))
      (var bytes = (index out at))
      (if (< (index capacities k) (+ total 1))
        (block
          (if (!= (cast bytes i64) 0)
            (block (call qdb_free (cast bytes <ptr i8>))))
          (var capacity = (* (+ total 1) 2))
          (= bytes (cast (call qdb_alloc capacity) <ptr u8>))
          (= capacities [k] capacity)))
      (= r 0)
      (while (< r n)
        (block
          (var at_row = (index offsets r))
          (var dst = (cast (+ (cast bytes i64) at_row) <ptr u8>))
          ;; An empty row reads no bytes of its view.
          (var copied = (call qdb_string_copy_bytes dst (field (index views r) Data)
                          (- (index offsets (+ r 1)) at_row)))
          (= r (+ r 1))))
      (= out [at] bytes)))

  ;; The rows of n a selection keeps; a null one keeps all.
  (fun qdb_selected_rows ((var selection <ptr u8>) (var n i64)) -> i64
    (block
      (if (== (cast selection i64) 0)
        (block (return n)))
      (var selected = 0)
      (var r = 0)
      (while (< r n)
        (block
          (if (!= (index selection r) (: 0 u8))
            (block (= selected (+ selected 1))))
          (= r (+ r 1))))
      (return selected)))

  ;; `selected` is the rows the view selects, or -1 when no step has counted
  ;; them; returns them, counted if the step needed them.
  (fun qdb_project_step
       ((var step <ptr ProjectStep>)
        (var view <ref TRowSet>)
        (var capacity i64)
        (var selected i64)
        (var fresh bool)) -> i64
    (block
      (var n = (field view RowCount))
      (var out = (call qdb_project_buffers step capacity))
      (var project = (index step 0))
      (var strings = (field project Strings))
      (var regexes = (field project Regexes))
      (var column_count = (field project ColumnCount))
      (var computed_count = (field project Computed))
      (var sources = (field project Sources))
      (var flags = (field project Flags))
      (var tables = (field project Tables))
      (if (&& fresh (!= (cast (field project Prepare) i64) 0))
        (block (call (field project Prepare) view strings regexes tables)))
      (if (> computed_count 0)
        (block
          ;; A dropped row raises no error. When at least half of the rows are
          ;; selected, the loop without the mask evaluates them all and defers
          ;; their errors: a failure runs the masked loop, which raises a
          ;; selected row's error. A sparser window runs the masked loop alone.
          (var selection = (field view Selection))
          (if (< selected 0)
            (block (= selected (call qdb_selected_rows selection n))))
          (var evaluated = selection)
          (if (>= (* selected 2) n)
            (block (= evaluated (cast 0 <ptr u8>))))
          (var saved = (call qdb_row_errors_begin))
          (call (field project Entry) view out strings regexes evaluated tables)
          (if (!= (call qdb_row_errors_end saved) 0)
            (block
              (call (field project Entry) view out strings regexes selection tables)))
          (var k = 0)
          (while (< k computed_count)
            (block
              (if (!= (& (index flags k) 1) 0)
                (block (call qdb_project_strings step out k n selection)))
              (= k (+ k 1))))
          (call qdb_string_arena_reset strings)))

      (var out_columns = (field project Columns))
      (var input_columns = (field view Columns))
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
              (var data = (cast (index out c) <ptr i8>))
              (var mask = (cast 0 <ptr u8>))
              (if (!= (& c_flags 2) 0)
                (block (= mask (index out (+ computed_count c)))))
              (var offsets = (cast 0 <ptr i64>))
              (var offset_width = (: 0 u8))
              (if (!= (& c_flags 1) 0)
                (block
                  (= data (cast (index out (+ (* computed_count 3) c)) <ptr i8>))
                  (= offsets (cast (index out (+ (* computed_count 2) c)) <ptr i64>))
                  (= offset_width (: 8 u8))))
              (call qdb_project_set_column (index out_columns i) data mask offsets offset_width)))
          (= i (+ i 1))))
      (field_assign view Columns out_columns)
      (field_assign view ColumnCount column_count)
      (field_assign view Hash (cast 0 <ptr u64>))
      (return selected)))

  ;; Runs `count` steps over view, in buffers of `capacity` rows;
  ;; instrumentation observes the rows of each when `observe`. `fresh`: the view
  ;; starts an input batch for these steps.
  (fun qdb_pipeline_run
       ((var steps <ptr PipelineStep>)
        (var count i64)
        (var view <ptr TRowSet>)
        (var capacity i64)
        (var observe bool)
        (var fresh bool))
    (block
      (var selected = -1)
      (var k = 0)
      (while (< k count)
        (block
          (var step = (index steps k))
          (if (== (field step Kind) 0)
            (block
              (= selected (call qdb_filter_step (cast (field step State) <ptr FilterStep>) (index view 0) capacity fresh)))
            (block
              (= selected (call qdb_project_step (cast (field step State) <ptr ProjectStep>) (index view 0) capacity selected fresh))))
          (if observe
            (block (call qdb_observe_step view k)))
          (= k (+ k 1))))))

  ;; Points the view at the rows [start, start + rows) of batch.
  (fun qdb_pipeline_slice
       ((var pipeline <ptr PipelineState>)
        (var batch <ref TRowSet>)
        (var start i64)
        (var rows i64))
    (block
      (var state = (index pipeline 0))
      (var count = (field state InputColumns))
      (if (!= (field batch ColumnCount) count)
        (block (call qdb_kernel_fail "pipeline: the batch does not have the columns of its words")))
      (var layouts = (field state Layouts))
      (var source = (field batch Columns))
      (var columns = (field state ViewColumns))
      (var c = 0)
      (while (< c count)
        (block
          (var column = (index source c))
          (var layout = (index layouts c))
          (if (> layout 0)
            (block
              (field_assign column Data
                (cast (+ (cast (field column Data) i64) (* start layout)) <ptr i8>))))
          (if (== layout 0)
            (block
              (var bit = (+ (cast (field column DataBitOffset) i64) start))
              (field_assign column Data
                (cast (+ (cast (field column Data) i64) (>> bit 3)) <ptr i8>))
              (field_assign column DataBitOffset (cast (& bit 7) i32))))
          ;; A string's bytes are at Data + Offsets[row] - Offsets[0]: the window's
          ;; first row starts its Data.
          (if (< layout 0)
            (block
              (var width = (cast (field column OffsetWidth) i64))
              (var offsets = (field column Offsets))
              (var skipped = 0)
              (if (== width 4)
                (block
                  (var offsets32 = (cast offsets <ptr i32>))
                  (= skipped (cast (- (index offsets32 start) (index offsets32 0)) i64)))
                (block (= skipped (- (index offsets start) (index offsets 0)))))
              (field_assign column Data
                (cast (+ (cast (field column Data) i64) skipped) <ptr i8>))
              (field_assign column Offsets
                (cast (+ (cast offsets i64) (* start width)) <ptr i64>))))
          (if (!= (cast (field column Mask) i64) 0)
            (block
              (var mask_bit = (+ (cast (field column MaskBitOffset) i64) start))
              (field_assign column Mask
                (cast (+ (cast (field column Mask) i64) (>> mask_bit 3)) <ptr u8>))
              (field_assign column MaskBitOffset (cast (& mask_bit 7) i32))))
          (= columns [c] column)
          (= c (+ c 1))))
      (var view = (field state View))
      (field_assign (index view 0) Columns columns)
      (field_assign (index view 0) ColumnCount count)
      (field_assign (index view 0) RowCount rows)
      (var selection = (field batch Selection))
      (if (!= (cast selection i64) 0)
        (block (= selection (cast (+ (cast selection i64) start) <ptr u8>))))
      (field_assign (index view 0) Selection selection)
      (var hash = (field batch Hash))
      (if (!= (cast hash i64) 0)
        (block (= hash (cast (+ (cast hash i64) (* start 8)) <ptr u64>))))
      (field_assign (index view 0) Hash hash)
      (field_assign (index view 0) Destroy (cast 0 <ptr i64>))
      (field_assign (index view 0) Private (cast 0 <ptr i64>))
      (field_assign (index view 0) RefCount 1)))

  (fun qdb_output_bit ((var bits <ptr u8>) (var at i64)) -> i64
    (block (return (& (>> (cast (index bits (>> at 3)) i64) (& at 7)) 1))))

  ;; Sets bit `at` of zeroed bits to `bit`.
  (fun qdb_output_set_bit ((var bits <ptr u8>) (var at i64) (var bit i64))
    (block
      (var byte = (>> at 3))
      (= bits [byte] (cast (| (cast (index bits byte) i64) (<< bit (& at 7))) u8))))

  ;; The buffers of the output for a batch of `capacity` rows; a mask only once
  ;; a window brings NULLs.
  (fun qdb_output_begin ((var output <ptr PipelineOutput>) (var capacity i64))
    (block
      (var count = (field (index output 0) Count))
      (var layouts = (field (index output 0) Layouts))
      (var bytes = (field (index output 0) Bytes))
      (var allocated = count)
      (if (< allocated 1)
        (block (= allocated 1)))
      (var columns =
        (cast (call qdb_alloc (* allocated (call builtin::sizeof (cast 0 <ptr TColumn>)))) <ptr TColumn>))
      (var c = 0)
      (while (< c count)
        (block
          (var layout = (index layouts c))
          (var data = (cast 0 <ptr i8>))
          (var offsets = (cast 0 <ptr i64>))
          (var offset_width = (: 0 u8))
          (if (> layout 0)
            (block (= data (call qdb_alloc (* capacity layout)))))
          (if (== layout 0)
            (block (= data (call qdb_alloc_zeroed (call qdb_mask_bytes capacity)))))
          ;; A string's bytes grow as windows append them.
          (if (< layout 0)
            (block
              (= offsets (cast (call qdb_alloc (* (+ capacity 1) 8)) <ptr i64>))
              (= offsets [0] 0)
              (= offset_width (: 8 u8))
              (= bytes [c] 64)
              (= data (call qdb_alloc 64))))
          (call qdb_project_set_column (index columns c) data (cast 0 <ptr u8>) offsets offset_width)
          (= c (+ c 1))))
      (field_assign (index output 0) Columns columns)
      (field_assign (index output 0) Rows 0)
      (field_assign (index output 0) Hash (cast 0 <ptr u64>))))

  ;; Appends the bits of the rows of view that `selection` keeps, the bits
  ;; [from, from + n) of `source`, at bit `at` of zeroed `target`. A null source
  ;; has every bit set.
  (fun qdb_output_bits
       ((var target <ptr u8>) (var at i64) (var source <ptr u8>) (var from i64) (var n i64)
        (var selection <ptr u8>))
    (block
      (var all = (== (cast selection i64) 0))
      (var w = at)
      (var r = 0)
      (while (< r n)
        (block
          (if (|| all (!= (index selection r) (: 0 u8)))
            (block
              (var bit = 1)
              (if (!= (cast source i64) 0)
                (block (= bit (call qdb_output_bit source (+ from r)))))
              (call qdb_output_set_bit target w bit)
              (= w (+ w 1))))
          (= r (+ r 1))))))

  ;; Packs the `n` values of `width` bytes at source that `selection` keeps to
  ;; target. Every row is stored and the next one overwrites a dropped row, so
  ;; the loop has no branch: the target holds room for all n. A true compare is
  ;; -1 as a number, so w steps by subtracting it.
  (fun qdb_output_values
       ((var target <ptr u8>) (var source <ptr u8>) (var width i64) (var n i64) (var selection <ptr u8>))
    (block
      (if (== (cast selection i64) 0)
        (block
          (var copied = (call builtin::memcpy target source (* n width)))
          (return)))
      (var w = 0)
      (var r = 0)
      (if (== width 8)
        (block
          (var from = (cast source <ptr i64>))
          (var to = (cast target <ptr i64>))
          (while (< r n)
            (block
              (= to [w] (index from r))
              (= w (- w (cast (!= (index selection r) (: 0 u8)) i64)))
              (= r (+ r 1))))
          (return)))
      (if (== width 4)
        (block
          (var from = (cast source <ptr i32>))
          (var to = (cast target <ptr i32>))
          (while (< r n)
            (block
              (= to [w] (index from r))
              (= w (- w (cast (!= (index selection r) (: 0 u8)) i64)))
              (= r (+ r 1))))
          (return)))
      (if (== width 16)
        (block
          (var from = (cast source <ptr i64>))
          (var to = (cast target <ptr i64>))
          (while (< r n)
            (block
              (= to [(* w 2)] (index from (* r 2)))
              (= to [(+ (* w 2) 1)] (index from (+ (* r 2) 1)))
              (= w (- w (cast (!= (index selection r) (: 0 u8)) i64)))
              (= r (+ r 1))))
          (return)))
      (if (== width 2)
        (block
          (var from = (cast source <ptr i16>))
          (var to = (cast target <ptr i16>))
          (while (< r n)
            (block
              (= to [w] (index from r))
              (= w (- w (cast (!= (index selection r) (: 0 u8)) i64)))
              (= r (+ r 1))))
          (return)))
      (while (< r n)
        (block
          (= target [w] (index source r))
          (= w (- w (cast (!= (index selection r) (: 0 u8)) i64)))
          (= r (+ r 1))))))

  ;; Appends the strings of the `n` rows of `column` that `selection` keeps to
  ;; string column c of the output, from row `at` on.
  (fun qdb_output_strings
       ((var output <ptr PipelineOutput>) (var c i64) (var column TColumn) (var at i64) (var n i64)
        (var selection <ptr u8>))
    (block
      (var all = (== (cast selection i64) 0))
      (var columns = (field (index output 0) Columns))
      (var bytes = (field (index output 0) Bytes))
      (var target = (index columns c))
      (var offsets = (field target Offsets))
      (var wide = (== (field column OffsetWidth) (: 8 u8)))
      (var from64 = (field column Offsets))
      (var from32 = (cast (field column Offsets) <ptr i32>))
      (var base = 0)
      (if wide
        (block (= base (index from64 0)))
        (block (= base (cast (index from32 0) i64))))
      ;; Room for the rows' bytes before they are copied: one reallocation at most.
      (var end = (index offsets at))
      (var total = end)
      (var r = 0)
      (while (< r n)
        (block
          (if (|| all (!= (index selection r) (: 0 u8)))
            (block
              (if wide
                (block (= total (+ total (- (index from64 (+ r 1)) (index from64 r)))))
                (block (= total (+ total (cast (- (index from32 (+ r 1)) (index from32 r)) i64)))))))
          (= r (+ r 1))))
      (var data = (cast (field target Data) <ptr u8>))
      (if (> total (index bytes c))
        (block
          (var capacity = (* total 2))
          (= data (cast (call qdb_realloc (cast data <ptr i8>) end capacity) <ptr u8>))
          (= bytes [c] capacity)
          (field_assign (index columns c) Data (cast data <ptr i8>))))
      (var source = (cast (field column Data) <ptr u8>))
      (var w = at)
      (= r 0)
      (while (< r n)
        (block
          (if (|| all (!= (index selection r) (: 0 u8)))
            (block
              (var begin = 0)
              (var size = 0)
              (if wide
                (block
                  (= begin (- (index from64 r) base))
                  (= size (- (index from64 (+ r 1)) (index from64 r))))
                (block
                  (= begin (cast (- (index from32 r) (cast base i32)) i64))
                  (= size (cast (- (index from32 (+ r 1)) (index from32 r)) i64))))
              (var copied = (call builtin::memcpy
                              (cast (+ (cast data i64) end) <ptr u8>)
                              (cast (+ (cast source i64) begin) <ptr u8>) size))
              (= end (+ end size))
              (= w (+ w 1))
              (= offsets [w] end)))
          (= r (+ r 1))))))

  ;; Appends the rows view selects to the output, which holds the rows of a
  ;; batch of `capacity` rows.
  (fun qdb_output_append ((var output <ptr PipelineOutput>) (var view <ptr TRowSet>) (var capacity i64))
    (block
      (var n = (field (index view 0) RowCount))
      (var selection = (field (index view 0) Selection))
      (var selected = (call qdb_selected_rows selection n))
      (if (== selected 0)
        (block (return)))
      (if (== (cast (field (index output 0) Columns) i64) 0)
        (block (call qdb_output_begin output capacity)))
      (var at = (field (index output 0) Rows))
      (var count = (field (index output 0) Count))
      (var layouts = (field (index output 0) Layouts))
      (var columns = (field (index output 0) Columns))
      (var source = (field (index view 0) Columns))
      (var c = 0)
      (while (< c count)
        (block
          (var column = (index source c))
          (var layout = (index layouts c))
          (var target = (index columns c))
          (if (> layout 0)
            (block
              (call qdb_output_values
                (cast (+ (cast (field target Data) i64) (* at layout)) <ptr u8>)
                (cast (field column Data) <ptr u8>) layout n selection)))
          (if (== layout 0)
            (block
              (call qdb_output_bits (cast (field target Data) <ptr u8>) at (cast (field column Data) <ptr u8>)
                (cast (field column DataBitOffset) i64) n selection)))
          (if (< layout 0)
            (block (call qdb_output_strings output c column at n selection)))
          (var mask = (field target Mask))
          (if (&& (== (cast mask i64) 0) (!= (cast (field column Mask) i64) 0))
            (block
              ;; The rows appended before had no NULLs.
              (= mask (cast (call qdb_alloc_zeroed (call qdb_mask_bytes capacity)) <ptr u8>))
              (call qdb_output_bits mask 0 (cast 0 <ptr u8>) 0 at (cast 0 <ptr u8>))
              (field_assign (index columns c) Mask mask)))
          (if (!= (cast mask i64) 0)
            (block
              (call qdb_output_bits mask at (field column Mask) (cast (field column MaskBitOffset) i64) n
                selection)))
          (field_assign (index columns c) Dictionary (field column Dictionary))
          (= c (+ c 1))))
      ;; The hashes go on only if every window brought them.
      (var hash = (field (index view 0) Hash))
      (var hashes = (field (index output 0) Hash))
      (if (&& (== at 0) (!= (cast hash i64) 0))
        (block
          (= hashes (cast (call qdb_alloc (* capacity 8)) <ptr u64>))
          (field_assign (index output 0) Hash hashes)))
      (if (!= (cast hashes i64) 0)
        (block
          (if (== (cast hash i64) 0)
            (block
              (call qdb_free (cast hashes <ptr i8>))
              (field_assign (index output 0) Hash (cast 0 <ptr u64>)))
            (block
              (call qdb_output_values
                (cast (+ (cast hashes i64) (* at 8)) <ptr u8>)
                (cast hash <ptr u8>) 8 n selection)))))
      (field_assign (index output 0) Rows (+ at selected))))

  ;; Hands the output's rows on in out. A column of dictionary codes keeps its
  ;; dictionary, so out then takes the batch, which owns it; returns whether it
  ;; did.
  (fun qdb_output_emit ((var output <ptr PipelineOutput>) (var out <ref TRowSet>) (var batch <ptr TRowSet>))
       -> bool
    (block
      (var count = (field (index output 0) Count))
      (var columns = (field (index output 0) Columns))
      (var hashes = (field (index output 0) Hash))
      (var take = #f)
      (var buffers = 1)
      (var c = 0)
      (while (< c count)
        (block
          (var column = (index columns c))
          (= buffers (+ buffers 1))
          (if (!= (cast (field column Mask) i64) 0)
            (block (= buffers (+ buffers 1))))
          (if (!= (cast (field column Offsets) i64) 0)
            (block (= buffers (+ buffers 1))))
          (if (!= (cast (field column Dictionary) i64) 0)
            (block (= take #t)))
          (= c (+ c 1))))
      (if (!= (cast hashes i64) 0)
        (block (= buffers (+ buffers 1))))
      (var inputs = 0)
      (if take
        (block (= inputs 1)))
      (call qdb_rowset_init out columns count (field (index output 0) Rows) (cast 0 <ptr u8>) buffers inputs)
      (call qdb_rowset_own out 0 (cast columns <ptr i8>))
      (var owned = 1)
      (= c 0)
      (while (< c count)
        (block
          (var column = (index columns c))
          (call qdb_rowset_own out owned (field column Data))
          (= owned (+ owned 1))
          (if (!= (cast (field column Mask) i64) 0)
            (block
              (call qdb_rowset_own out owned (cast (field column Mask) <ptr i8>))
              (= owned (+ owned 1))))
          (if (!= (cast (field column Offsets) i64) 0)
            (block
              (call qdb_rowset_own out owned (cast (field column Offsets) <ptr i8>))
              (= owned (+ owned 1))))
          (= c (+ c 1))))
      (if (!= (cast hashes i64) 0)
        (block
          (call qdb_rowset_own out owned (cast hashes <ptr i8>))
          (field_assign out Hash hashes)))
      (if take
        (block (call qdb_rowset_take out (index batch 0))))
      (field_assign (index output 0) Columns (cast 0 <ptr TColumn>))
      (field_assign (index output 0) Rows 0)
      (field_assign (index output 0) Hash (cast 0 <ptr u64>))
      (return take)))

  (fun qdb_pipeline_passing ((var state PipelineState)) -> bool
    (block
      (if (== (cast (field state SinkPassing) i64) 0)
        (block (return #f)))
      (return (call (field state SinkPassing) (field state Sink)))))

  ;; Runs the windows of batch from Next on through the steps and the sink. An
  ;; output of the aggregate ends the call: the batch is kept for the windows
  ;; left. The output's rows of the batch go out once its last window is done.
  ;; A batch of a scan the task reads (qdb_batch_windowed) has its windows
  ;; decoded by the scan, which drops those its runtime filters reject.
  (fun qdb_pipeline_windows
       ((var pipeline <ptr PipelineState>)
        (var batch <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var state = (index pipeline 0))
      (var n = (field (index batch 0) RowCount))
      (var window = (field state Window))
      (var view = (field state View))
      (var sink = (field state Sink))
      (var rows_out = (field state Output))
      (var windowed = (!= (call qdb_batch_windowed batch) 0))
      (while (< (field (index pipeline 0) Next) n)
        (block
          (var start = (field (index pipeline 0) Next))
          (var rows = (- n start))
          (if (> rows window)
            (block (= rows window)))
          (field_assign (index pipeline 0) Next (+ start rows))
          (var selected = rows)
          (if windowed
            (block (= selected (call qdb_batch_window batch start rows view)))
            (block (call qdb_pipeline_slice pipeline (index batch 0) start rows)))
          (if (> selected 0)
            (block
              ;; Step -1: a scan the task reads, the stage before the first step.
              (call qdb_observe_step view -1)
              (call qdb_pipeline_run (field state Steps) (field state StepCount) view window #t
                (field (index pipeline 0) Fresh))
              (field_assign (index pipeline 0) Fresh #f)
              (if (&& (!= (cast sink i64) 0) (! (call qdb_pipeline_passing state)))
                (block
                  (var status = (call (field state SinkExecute) sink 0 view output))
                  (if (== status (call qdb_kernel_error))
                    (block (return status)))
                  (if (&& (|| (> (field output RowCount) 0) (!= (cast (field output Private) i64) 0))
                          (< (+ start rows) n))
                    (block
                      (if (== (cast (field (index pipeline 0) Kept) i64) 0)
                        (block (field_assign (index pipeline 0) Kept (call qdb_kernel_keep batch))))
                      (return (call qdb_kernel_has_output)))))
                (block
                  (if (!= (cast sink i64) 0)
                    (block
                      (call qdb_pipeline_run (field state Tail) (field state TailCount) view window #f
                        (field (index pipeline 0) TailFresh))
                      (field_assign (index pipeline 0) TailFresh #f)))
                  (call qdb_output_append rows_out view n)))))))
      (var kept = (field (index pipeline 0) Kept))
      (field_assign (index pipeline 0) Kept (cast 0 <ptr TRowSet>))
      (var taken = #f)
      (if (> (field (index rows_out 0) Rows) 0)
        (block (= taken (call qdb_output_emit rows_out output batch))))
      (if (!= (cast kept i64) 0)
        (block
          (if taken
            (block (call qdb_kernel_forget kept))
            (block (call qdb_kernel_release kept)))))
      (return (call qdb_kernel_need_input 0))))

  (fun qdb_pipeline_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var pipeline = (cast state <ptr PipelineState>))
      (var current = (index pipeline 0))
      (var sink = (field current Sink))
      (var aggregating = (&& (!= (cast sink i64) 0) (! (call qdb_pipeline_passing current))))
      ;; The call without input asks for the next output: the windows of a kept
      ;; batch, or the aggregate's.
      (if (== port (call qdb_kernel_no_input))
        (block
          (var kept = (field current Kept))
          (if (!= (cast kept i64) 0)
            (block (return (call qdb_pipeline_windows pipeline kept output))))
          (if (! aggregating)
            (block (return (call qdb_kernel_need_input 0))))
          (return (call (field current SinkExecute) sink port input output))))
      ;; A null input ends its port: the aggregate emits what it holds.
      (if (== (cast input i64) 0)
        (block
          (if (! aggregating)
            (block (return (call qdb_kernel_finished))))
          (return (call (field current SinkExecute) sink port input output))))
      (if (== (field (index input 0) RowCount) 0)
        (block (return (call qdb_kernel_need_input 0))))
      (field_assign (index pipeline 0) Next 0)
      (field_assign (index pipeline 0) Fresh #t)
      (field_assign (index pipeline 0) TailFresh #t)
      (return (call qdb_pipeline_windows pipeline input output))))

  ;; Takes a watermark of input port 0 (EKernelFlush). The host flushes only between batches, and
  ;; the steps keep no row of a batch past it: without a sink the bound holds for the output. A
  ;; sink answers for itself.
  (fun qdb_pipeline_flush
       ((var state <ptr u8>)
        (var port i64)
        (var bound u64)
        (var output <ref TRowSet>)) -> i64
    (block
      (var pipeline = (cast state <ptr PipelineState>))
      (var current = (index pipeline 0))
      (var sink = (field current Sink))
      (if (== (cast sink i64) 0)
        (block (return (call qdb_kernel_flush_passed))))
      (return (call (field current SinkFlush) sink port bound output)))))
