(block
  (pragma language overloads)

  ;; The heap keeps the last item of the order at index 0.
  ;;
  ;; Every entry point takes a user context that the comparison receives: the
  ;; caller overloads heap_less on its own context type, so the sort keys stay
  ;; outside the items.

  (fun heap_swap [Item]
       ((var items <ptr Item>)
        (var left i64)
        (var right i64))
    (block
      (var item = (index items left))
      (= items [left] (index items right))
      (= items [right] item)))

  ;; Moves a hole down instead of swapping at every level: one store per level
  ;; plus one at the end, rather than three.
  (fun heap_sift_down [Ctx Item]
       ((var items <ptr Item>)
        (var size i64)
        (var root i64)
        (var ctx Ctx))
    (block
      (if (< root size)
        (block
          (var item = (index items root))
          (var current = root)
          (var done bool)
          (= done #f)
          (while (! done)
            (block
              (var left = (+ (* current 2) 1))
              (if (< left size)
                (block
                  (var candidate = left)
                  (var right = (+ left 1))
                  (if (&& (< right size)
                          (call heap_less ctx
                                (index items left) (index items right)))
                    (block
                      (= candidate right)))
                  (if (call heap_less ctx item (index items candidate))
                    (block
                      (= items [current] (index items candidate))
                      (= current candidate))
                    (block
                      (= done #t))))
                (block
                  (= done #t)))))
          (= items [current] item)))))

  (fun heapify [Ctx Item]
       ((var items <ptr Item>)
        (var size i64)
        (var ctx Ctx))
    (block
      (if (> size 1)
        (block
          (var root = (// (- size 2) 2))
          (var done bool)
          (= done #f)
          (while (! done)
            (block
              (call heap_sift_down items size root ctx)
              (if (== root 0)
                (block
                  (= done #t))
                (block
                  (= root (- root 1))))))))))

  ;; Returns the resulting size, so a caller can tell that an empty heap kept
  ;; nothing instead of losing the item without a trace.
  (fun heap_replace_top [Ctx Item]
       ((var items <ptr Item>)
        (var size i64)
        (var item Item)
        (var ctx Ctx)) -> i64
    (block
      (if (<= size 0)
        (block
          (return 0)))
      (= items [0] item)
      (call heap_sift_down items size 0 ctx)
      (return size)))

  ;; The removed item is left at items[new_size].
  (fun heap_pop [Ctx Item]
       ((var items <ptr Item>)
        (var size i64)
        (var ctx Ctx)) -> i64
    (block
      (if (<= size 0)
        (block
          (return 0)))
      (var new_size = (- size 1))
      (if (> new_size 0)
        (block
          (call heap_swap items 0 new_size)
          (call heap_sift_down items new_size 0 ctx)))
      (return new_size)))

  ;; Keeps the first limit items of the order and sorts that prefix. The tail
  ;; holds unspecified values, not the remaining items.
  (fun heap_top_k [Ctx Item]
       ((var items <ptr Item>)
        (var size i64)
        (var limit i64)
        (var ctx Ctx)) -> i64
    (block
      (if (|| (<= size 0) (<= limit 0))
        (block
          (return 0)))

      (var kept = limit)
      (if (> kept size)
        (block
          (= kept size)))
      (call heapify items kept ctx)

      (var current = kept)
      (while (< current size)
        (block
          (var item = (index items current))
          (if (call heap_less ctx item (index items 0))
            (block
              (= kept (call heap_replace_top items kept item ctx))))
          (= current (+ current 1))))

      ;; The prefix is already a heap: pop it down to the sorted order.
      (var heap_size = kept)
      (while (> heap_size 1)
        (block
          (= heap_size (call heap_pop items heap_size ctx))))
      (return kept)))
)
