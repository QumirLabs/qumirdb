(block
  (use qumirdb)

  ;; An operator on the kernel ABI (#298): qdb_<op>_create takes the KernelParams
  ;; and the fnptrs of the query's entry points (slots) and lays out a private
  ;; state in the query heap; qdb_<op>_execute is the status loop over it. The
  ;; generated <op>_create and <op>_execute only forward to them.

  ;; A pipeline: the streaming operators of one task, filters and projects (the
  ;; steps), then optionally an aggregate (the sink), compiled into one kernel
  ;; (Neumann, PVLDB 4(9) 2011). With a sink, a batch goes through the pipeline
  ;; in windows: a window passes every step and the sink before the next one
  ;; starts, and the steps reuse their buffers, so the rows a step writes are
  ;; still in cache when the next one reads them (Menon et al., PVLDB 11(1)
  ;; 2017). Without a sink, the steps run over whole batches, into buffers the
  ;; output owns.
  ;;
  ;; Its words (PipelineStageWords, qdb/exec/plan_data.h): the rows of a window
  ;; (0 for whole batches), the count C of input columns and their layout codes
  ;; (a width in bytes, 0 for a bitmap, -1 for a string), the count of parts,
  ;; then per part the count of its words and its words. The parts are the
  ;; steps, the sink, and the steps that take its place once it hands rows
  ;; through (a partial aggregate).

  ;; A step whose expressions read dictionary tables (#790) fills them by its
  ;; Prepare function when an input batch starts, once for all of its windows:
  ;; a table holds the predicate of every entry of the batch's dictionary.
  ;; Prepare is null for a step without tables.

  ;; A filter step: the query's entry point fills the selection of a view and
  ;; returns the rows it keeps. Its words: the count of kept input columns, -1
  ;; to keep all of them, then their indices. In window mode the selection and
  ;; the kept columns are buffers of the step.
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
  ;; [K + k], and the offsets of the strings at [2K + k]; in window mode they
  ;; stay with the step, Bytes holding the capacity of a string's bytes at [k].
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

  (type PipelineState <struct
    (Params <ptr KernelParams>)
    (Window i64)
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
    ;; Whether the sink hands its rows through: null for a sink that never does.
    (SinkPassing <fnptr bool (<ptr u8>)>)
    ;; The rows the steps see: a window of the batch, or the whole batch.
    (View <ptr TRowSet>)
    (ViewColumns <ptr TColumn>)
    ;; The batch whose windows an output interrupted, and its next window.
    (Kept <ptr TRowSet>)
    (Next i64)
    (Owned <ptr OwnedBuffers>)>)

  (fun qdb_pipeline_create ((var params <ptr KernelParams>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var columns = (index words 1))
      (var at = (+ 2 columns))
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
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr PipelineState>)))
                         <ptr PipelineState>))
      (= state [0] (: (struct (
        (Params params)
        (Window (index words 0))
        (InputColumns columns)
        (Layouts (cast (+ (cast words i64) 16) <ptr i64>))
        (Parts parts)
        (NextPart 0)
        (Steps (cast (call qdb_alloc (* (+ part_count 1) step_bytes)) <ptr PipelineStep>))
        (StepCount 0)
        (Tail (cast (call qdb_alloc (* (+ part_count 1) step_bytes)) <ptr PipelineStep>))
        (TailCount 0)
        (Sink (cast 0 <ptr u8>))
        (SinkExecute (cast 0 <fnptr i64 (<ptr u8> i64 <ptr TRowSet> <ref TRowSet>)>))
        (SinkPassing (cast 0 <fnptr bool (<ptr u8>)>))
        (View (cast (call qdb_alloc_zeroed (call builtin::sizeof (cast 0 <ptr TRowSet>))) <ptr TRowSet>))
        (ViewColumns
          (cast (call qdb_alloc (* allocated (call builtin::sizeof (cast 0 <ptr TColumn>)))) <ptr TColumn>))
        (Kept (cast 0 <ptr TRowSet>))
        (Next 0)
        (Owned (call qdb_owned_buffers)))) PipelineState))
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
        (var passing <fnptr bool (<ptr u8>)>))
    (block
      (var states = (cast pipeline <ptr PipelineState>))
      (field_assign (index states 0) Sink sink)
      (field_assign (index states 0) SinkExecute execute)
      (field_assign (index states 0) SinkPassing passing)))

  ;; A buffer of `bytes` for the rows of a view: owned by the output in batch
  ;; mode (owned is not null), else the caller keeps it.
  (fun qdb_pipeline_alloc ((var bytes i64) (var owned <ptr OwnedBuffers>)) -> <ptr i8>
    (block
      (var buffer = (call qdb_alloc bytes))
      (if (!= (cast owned i64) 0)
        (block (call qdb_owned_add owned buffer)))
      (return buffer)))

  ;; Returns the rows the view selects after the step. `fresh`: the view starts
  ;; an input batch.
  (fun qdb_filter_step
       ((var step <ptr FilterStep>)
        (var view <ref TRowSet>)
        (var owned <ptr OwnedBuffers>)
        (var capacity i64)
        (var fresh bool)) -> i64
    (block
      (var filter = (index step 0))
      (if (&& fresh (!= (cast (field filter Prepare) i64) 0))
        (block (call (field filter Prepare) view (field filter Strings) (field filter Regexes) (field filter Tables))))
      (var n = (field view RowCount))
      (var kept = (field filter Kept))
      (var batch = (!= (cast owned i64) 0))
      (var selection = (field filter Selection))
      (if batch
        (block (= selection (cast (call qdb_pipeline_alloc n owned) <ptr u8>))))
      (if (&& (! batch) (== (cast selection i64) 0))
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
          (var column_bytes = (* (+ kept 1) (call builtin::sizeof (cast 0 <ptr TColumn>))))
          (if batch
            (block (= narrowed (cast (call qdb_pipeline_alloc column_bytes owned) <ptr TColumn>))))
          (if (&& (! batch) (== (cast narrowed i64) 0))
            (block
              (= narrowed (cast (call qdb_alloc column_bytes) <ptr TColumn>))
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

  ;; The buffers of a project step for `rows` rows: fresh ones in batch mode,
  ;; which the output owns but for the scratch views of the strings, else the
  ;; step's, allocated once.
  (fun qdb_project_buffers
       ((var step <ptr ProjectStep>) (var rows i64) (var owned <ptr OwnedBuffers>)) -> <ptr <ptr u8>>
    (block
      (var project = (index step 0))
      (var computed_count = (field project Computed))
      (var batch = (!= (cast owned i64) 0))
      (if (&& (! batch) (!= (cast (field project Out) i64) 0))
        (block (return (field project Out))))
      (var widths = (field project Widths))
      (var flags = (field project Flags))
      (var out = (cast (call qdb_alloc_zeroed (* (+ (* computed_count 4) 1) 8)) <ptr <ptr u8>>))
      (var k = 0)
      (while (< k computed_count)
        (block
          (var string = (!= (& (index flags k) 1) 0))
          ;; The slot and mask bit of a row the selection drops hold undefined
          ;; bits, which no consumer reads (TRowSet::Selection).
          (var data = (call qdb_alloc (* rows (index widths k))))
          (if (&& batch (! string))
            (block (call qdb_owned_add owned data)))
          (= out [k] (cast data <ptr u8>))
          (if (!= (& (index flags k) 2) 0)
            (block
              (= out [(+ computed_count k)]
                (cast (call qdb_pipeline_alloc (call qdb_mask_bytes rows) owned) <ptr u8>))))
          (if string
            (block
              (= out [(+ (* computed_count 2) k)]
                (cast (call qdb_pipeline_alloc (* (+ rows 1) 8) owned) <ptr u8>))))
          (= k (+ k 1))))
      (if (! batch)
        (block
          (field_assign (index step 0) Out out)
          (field_assign (index step 0) Bytes
            (cast (call qdb_alloc_zeroed (* (+ computed_count 1) 8)) <ptr i64>))
          (field_assign (index step 0) Columns
            (cast (call qdb_alloc
                    (* (+ (field project ColumnCount) 1) (call builtin::sizeof (cast 0 <ptr TColumn>))))
                  <ptr TColumn>))))
      (return out)))

  ;; Copies the strings of computed column k, the views the entry point wrote at
  ;; out[k], into offsets at out[2K + k] and bytes at out[3K + k]; a row the
  ;; selection drops is empty.
  (fun qdb_project_strings
       ((var step <ptr ProjectStep>)
        (var out <ptr <ptr u8>>)
        (var k i64)
        (var n i64)
        (var selection <ptr u8>)
        (var owned <ptr OwnedBuffers>))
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
      (var bytes = (cast 0 <ptr u8>))
      (if (!= (cast owned i64) 0)
        (block (= bytes (cast (call qdb_pipeline_alloc (+ total 1) owned) <ptr u8>)))
        (block
          (var capacities = (field project Bytes))
          (= bytes (index out at))
          (if (< (index capacities k) (+ total 1))
            (block
              (if (!= (cast bytes i64) 0)
                (block (call qdb_free (cast bytes <ptr i8>))))
              (var capacity = (* (+ total 1) 2))
              (= bytes (cast (call qdb_alloc capacity) <ptr u8>))
              (= capacities [k] capacity)))))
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
        (var owned <ptr OwnedBuffers>)
        (var capacity i64)
        (var selected i64)
        (var fresh bool)) -> i64
    (block
      (var n = (field view RowCount))
      (var batch = (!= (cast owned i64) 0))
      (var rows = capacity)
      (if batch
        (block (= rows n)))
      (var out = (call qdb_project_buffers step rows owned))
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
                (block
                  (call qdb_project_strings step out k n selection owned)
                  ;; In batch mode the views were scratch.
                  (if batch
                    (block (call qdb_free (cast (index out k) <ptr i8>))))))
              (= k (+ k 1))))
          (call qdb_string_arena_reset strings)))

      (var out_columns = (field project Columns))
      (if batch
        (block
          (= out_columns
            (cast (call qdb_pipeline_alloc
                    (* (+ column_count 1) (call builtin::sizeof (cast 0 <ptr TColumn>))) owned)
                  <ptr TColumn>))))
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
      (if batch
        (block (call qdb_free (cast out <ptr i8>))))
      (field_assign view Columns out_columns)
      (field_assign view ColumnCount column_count)
      (field_assign view Hash (cast 0 <ptr u64>))
      (return selected)))

  ;; Runs `count` steps over view; instrumentation observes the rows of each
  ;; when `observe`. `fresh`: the view starts an input batch for these steps.
  (fun qdb_pipeline_run
       ((var steps <ptr PipelineStep>)
        (var count i64)
        (var view <ptr TRowSet>)
        (var owned <ptr OwnedBuffers>)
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
              (= selected (call qdb_filter_step (cast (field step State) <ptr FilterStep>) (index view 0) owned capacity fresh)))
            (block
              (= selected (call qdb_project_step (cast (field step State) <ptr ProjectStep>) (index view 0) owned capacity selected fresh))))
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

  ;; A batch that leaves the task starts its string offsets at 0 (TColumn): the
  ;; rows of a batch past its first get offsets of their own.
  (fun qdb_pipeline_rebase_strings ((var view <ptr TRowSet>) (var owned <ptr OwnedBuffers>))
    (block
      (var rows = (field (index view 0) RowCount))
      (var columns = (field (index view 0) Columns))
      (var count = (field (index view 0) ColumnCount))
      (var c = 0)
      (while (< c count)
        (block
          (var column = (index columns c))
          (var width = (cast (field column OffsetWidth) i64))
          (if (== width 4)
            (block
              (var offsets32 = (cast (field column Offsets) <ptr i32>))
              (var base32 = (index offsets32 0))
              (if (!= base32 (: 0 i32))
                (block
                  (var rebased32 = (cast (call qdb_pipeline_alloc (* (+ rows 1) 4) owned) <ptr i32>))
                  (var r32 = 0)
                  (while (<= r32 rows)
                    (block
                      (= rebased32 [r32] (- (index offsets32 r32) base32))
                      (= r32 (+ r32 1))))
                  (field_assign column Offsets (cast rebased32 <ptr i64>))
                  (= columns [c] column)))))
          (if (== width 8)
            (block
              (var offsets = (field column Offsets))
              (var base = (index offsets 0))
              (if (!= base 0)
                (block
                  (var rebased = (cast (call qdb_pipeline_alloc (* (+ rows 1) 8) owned) <ptr i64>))
                  (var r = 0)
                  (while (<= r rows)
                    (block
                      (= rebased [r] (- (index offsets r) base))
                      (= r (+ r 1))))
                  (field_assign column Offsets rebased)
                  (= columns [c] column)))))
          (= c (+ c 1))))))

  (fun qdb_pipeline_passing ((var state PipelineState)) -> bool
    (block
      (if (== (cast (field state SinkPassing) i64) 0)
        (block (return #f)))
      (return (call (field state SinkPassing) (field state Sink)))))

  ;; Fills output with the rows [start, n) of batch through the steps, and the
  ;; tail once the sink hands rows through, in buffers output owns. Output takes
  ;; batch: the lent input, or the kept one.
  (fun qdb_pipeline_batch
       ((var pipeline <ptr PipelineState>)
        (var batch <ptr TRowSet>)
        (var start i64)
        (var output <ref TRowSet>)) -> i64
    (block
      (var state = (index pipeline 0))
      (var n = (field (index batch 0) RowCount))
      (var owned = (field state Owned))
      (var view = (field state View))
      (if (== start 0)
        (block (= view [0] (index batch 0)))
        (block
          (call qdb_pipeline_slice pipeline (index batch 0) start (- n start))
          ;; The view's columns are the pipeline's: the output gets its own copy.
          (var count = (field state InputColumns))
          (var column_bytes = (* (+ count 1) (call builtin::sizeof (cast 0 <ptr TColumn>))))
          (var copy = (cast (call qdb_pipeline_alloc column_bytes owned) <ptr TColumn>))
          (var source = (field state ViewColumns))
          (var c = 0)
          (while (< c count)
            (block
              (= copy [c] (index source c))
              (= c (+ c 1))))
          (field_assign (index view 0) Columns copy)))
      ;; A batch entered past its first row had the tables of the steps filled by
      ;; its windows; the tail starts on it.
      (call qdb_pipeline_run (field state Steps) (field state StepCount) view owned 0 #t (== start 0))
      (if (call qdb_pipeline_passing state)
        (block (call qdb_pipeline_run (field state Tail) (field state TailCount) view owned 0 #f #t)))
      (if (> start 0)
        (block (call qdb_pipeline_rebase_strings view owned)))
      (call qdb_rowset_from_view output (index view 0) owned (index batch 0))
      (if (== (cast batch i64) (cast (field state Kept) i64))
        (block
          (call qdb_kernel_forget batch)
          (field_assign (index pipeline 0) Kept (cast 0 <ptr TRowSet>))))
      (return (call qdb_kernel_need_input 0))))

  ;; Runs the windows of batch from Next on through the steps and the sink. An
  ;; output of the sink ends the call: the batch is kept for the windows left.
  (fun qdb_pipeline_windows
       ((var pipeline <ptr PipelineState>)
        (var batch <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var state = (index pipeline 0))
      (var n = (field (index batch 0) RowCount))
      (var window = (field state Window))
      (var view = (field state View))
      (while (< (field (index pipeline 0) Next) n)
        (block
          (var start = (field (index pipeline 0) Next))
          (if (call qdb_pipeline_passing state)
            (block (return (call qdb_pipeline_batch pipeline batch start output))))
          (var rows = (- n start))
          (if (> rows window)
            (block (= rows window)))
          (field_assign (index pipeline 0) Next (+ start rows))
          (call qdb_pipeline_slice pipeline (index batch 0) start rows)
          (call qdb_pipeline_run (field state Steps) (field state StepCount) view
            (cast 0 <ptr OwnedBuffers>) window #t (== start 0))
          (var status = (call (field state SinkExecute) (field state Sink) 0 view output))
          (if (== status (call qdb_kernel_error))
            (block (return status)))
          (if (|| (> (field output RowCount) 0) (!= (cast (field output Private) i64) 0))
            (block
              (if (< (+ start rows) n)
                (block
                  (if (== (cast (field (index pipeline 0) Kept) i64) 0)
                    (block (field_assign (index pipeline 0) Kept (call qdb_kernel_keep batch))))
                  (return (call qdb_kernel_has_output))))))))
      (var kept = (field (index pipeline 0) Kept))
      (if (!= (cast kept i64) 0)
        (block
          (call qdb_kernel_release kept)
          (field_assign (index pipeline 0) Kept (cast 0 <ptr TRowSet>))))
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
      (var has_sink = (!= (cast sink i64) 0))
      ;; The call without input asks for the next output: the windows of a kept
      ;; batch, or the sink's.
      (if (== port (call qdb_kernel_no_input))
        (block
          (var kept = (field current Kept))
          (if (!= (cast kept i64) 0)
            (block (return (call qdb_pipeline_windows pipeline kept output))))
          (if (|| (! has_sink) (call qdb_pipeline_passing current))
            (block (return (call qdb_kernel_need_input 0))))
          (return (call (field current SinkExecute) sink port input output))))
      ;; A null input ends its port: the sink emits what it holds.
      (if (== (cast input i64) 0)
        (block
          (if (|| (! has_sink) (call qdb_pipeline_passing current))
            (block (return (call qdb_kernel_finished))))
          (return (call (field current SinkExecute) sink port input output))))
      (if (== (field (index input 0) RowCount) 0)
        (block (return (call qdb_kernel_need_input 0))))
      (if (|| (! has_sink) (call qdb_pipeline_passing current))
        (block (return (call qdb_pipeline_batch pipeline input 0 output))))
      (field_assign (index pipeline 0) Next 0)
      (return (call qdb_pipeline_windows pipeline input output)))))
