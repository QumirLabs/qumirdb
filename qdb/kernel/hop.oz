(block
  (pragma language overloads)

  ;; A window is a range of rows of its batch, which the host cuts as a view; these
  ;; kernels compute what a view cannot share.

  ;; The windows of a batch differ by this value, so each has a buffer of its own.
  (fun hop_fill_window_start [Value]
       ((var out <ptr Value>) (var rows i64) (var start i64)) -> void
    (block
      (var value = (cast start Value))
      (var i = 0)
      (while (< i rows)
        (block
          (= out [i] value)
          (= i (+ i 1))))))

  (fun hop_rebase_offsets [Offset]
       ((var offsets <ptr Offset>) (var rows i64) (var out <ptr Offset>)) -> void
    (block
      (var base = (index offsets 0))
      (var i = 0)
      (while (<= i rows)
        (block
          (= out [i] (- (index offsets i) base))
          (= i (+ i 1))))))

  (fun hop_rebase_string_offsets
       ((var offsets <ptr i8>) (var width i64) (var rows i64) (var out <ptr i8>)) -> void
    (block
      (if (== width 4)
        (block
          (call hop_rebase_offsets (cast offsets <ptr i32>) rows (cast out <ptr i32>)))
        (block
          (call hop_rebase_offsets (cast offsets <ptr i64>) rows (cast out <ptr i64>))))))

  ;; The ids are those of batch 0 of a store (sort_rowids.oz), which the sort's
  ;; row-id materializer gathers by.
  (fun hop_select_rows
       ((var batch <ptr TRowSet>) (var time_column i64) (var row_ids <ptr i64>)) -> i64
    (block
      (var rs = (index batch 0))
      (var rows = (field rs RowCount))
      (var selection = (field rs Selection))
      (var has_selection = (!= (cast selection i64) 0))
      (var columns = (field rs Columns))
      (var time = (index columns time_column))
      (var mask = (field time Mask))
      (var has_mask = (!= (cast mask i64) 0))
      (var mask_offset = (cast (field time MaskBitOffset) i64))
      (var kept = 0)
      (var r = 0)
      (while (< r rows)
        (block
          (var keep = #t)
          (if has_selection
            (block (= keep (!= (index selection r) (: 0 u8)))))
          ;; The mask bit of an unselected row is undefined: read it only for a selected one.
          (if (&& keep has_mask)
            (block (= keep (call bitoff mask r mask_offset))))
          (if keep
            (block
              (= row_ids [kept] r)
              (= kept (+ kept 1))))
          (= r (+ r 1))))
      (return kept)))
)
