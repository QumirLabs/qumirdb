(block
  ;; Runtime filter kernel: every operation that reads or writes filter
  ;; contents. It has four entry points, at the end of this file:
  ;;   rf_build    adds a batch of hashes to a producer's contribution;
  ;;   rf_publish  merges the contributions into the published filter;
  ;;   rf_probe    tests a batch of hashes against the published filter;
  ;;   rf_insert   inserts a producer's queue into the shared Bloom filter.
  ;; C++ (qdb/exec/runtime_filter.cpp) provides the storage that the state
  ;; structs below point to, and owns publication and probe policy.
  ;; Conventions:
  ;;   - a null selection selects every row;
  ;;   - probes write a nonzero byte for a kept row and 0 otherwise, and
  ;;     return the number of kept rows;
  ;;   - a filter is a register-blocked Bloom filter of a power-of-two number
  ;;     of u64 words, at least 8 (see ---- Bloom ----).
  ;; Needs sort/radix.oz and aggregation/swiss_group.oz in the same program.

  ;; One producer's contribution; mirrors TRuntimeFilterBuildState.
  ;; Mode: 0 collecting      Keys holds every selected hash, repeats included,
  ;;                         until there are 2 * MaxKeys of them; one
  ;;                         compaction then tells mostly unique input from
  ;;                         duplicate-heavy input;
  ;;       1 deduplicating   Keys holds distinct hashes, at most MaxKeys;
  ;;       2 overflowing     more than MaxKeys distinct hashes wait for Bloom
  ;;                         storage, then move to the queues;
  ;;       3 Bloom           every hash goes to the Bloom filter.
  ;; The producers of a filter share its Bloom words (BloomWords of them), and
  ;; oz-lang has no atomics, so rf_build does not write them. It queues each
  ;; hash for the stripe of its word, word >> StripeShift: Queues holds
  ;; QueueRows hashes per stripe and QueueCounts their counts. C++ inserts a
  ;; full queue under the stripe's lock.
  ;; rf_build stops early when it needs C++ and names the need in Want:
  ;; 1 SortOrder, SortKeys and the set; 2 Bloom storage (BloomWords >= 0, 0 for
  ;; none, which drops the hashes); 3 the insertion of the full queue of Stripe.
  ;; Keys has room for KeyCount hashes and the rows of the call, but no more than
  ;; 2 * MaxKeys + 1: mode 0 stops at 2 * MaxKeys, mode 1 at MaxKeys + 1, and the
  ;; other modes add none.
  (type RuntimeFilterBuild <struct
    (MaxKeys i64)
    (Mode i64)
    (Want i64)
    (Keys <ptr u64>)
    (KeyCount i64)
    (SetCtrl <ptr u8>)
    (SetSlots <ptr u64>)
    (SetCapacity i64)
    (SortOrder <ptr u32>)
    (SortKeys <ptr u64>)
    (BloomWords i64)
    (StripeShift i64)
    (Queues <ptr u64>)
    (QueueCounts <ptr i64>)
    (QueueRows i64)
    (Stripe i64)>)

  ;; A finished contribution: exact keys, and the Bloom words of another
  ;; process's producers.
  (type RuntimeFilterPartial <struct
    (Keys <ptr u64>)
    (KeyCount i64)
    (Bloom <ptr u64>)
    (BloomWords i64)>)

  ;; Storage and result of a merge; mirrors TPublishState in C++.
  ;; Keys holds min(keys, MaxKeys + 1) entries, and the set of SetCapacity
  ;; entries stays at most half full with as many. Table is zeroed and has a
  ;; word for every two of min(keys, MaxKeys) keys, at least 8, rounded up to
  ;; a power of two.
  ;; Bloom is zeroed, or with BloomSeeded already holds one fragment, which
  ;; makes the result the Bloom words. Kind: 0 cannot answer, 1 the filter of
  ;; the distinct keys in Table (TableSize words), 2 the first BloomWords
  ;; words of Bloom, which rf_publish lowers when it folds them.
  (type RuntimeFilterPublish <struct
    (MaxKeys i64)
    (Keys <ptr u64>)
    (SetCtrl <ptr u8>)
    (SetSlots <ptr u64>)
    (SetCapacity i64)
    (Table <ptr u64>)
    (Bloom <ptr u64>)
    (BloomWords i64)
    (BloomSeeded i64)
    (Kind i64)
    (ExactKeys i64)
    (TableSize i64)
    (BloomSetBits i64)>)

  ;; The published filter: WordCount Bloom words, a power of two, at least 8.
  ;; Prefetch is nonzero when the filter is too large for the probing core's
  ;; cache (rf_bloom_probe).
  (type RuntimeFilterData <struct
    (Words <ptr u64>)
    (WordCount i64)
    (Prefetch i64)>)

  ;; splitmix64 finalizer.
  (fun rf_mix ((var value u64)) -> u64 (attrs inline)
    (block
      (= value (^ value (>> value (cast 30 u64))))
      (= value (* value (cast -4658895280553007687 u64)))
      (= value (^ value (>> value (cast 27 u64))))
      (= value (* value (cast -7723592293110705685 u64)))
      (return (^ value (>> value (cast 31 u64))))))

  (fun rf_selected ((var selection <ptr u8>) (var row i64)) -> bool (attrs inline)
    (block
      (if (== (cast selection i64) (: 0 i64))
        (block (return #t)))
      (return (!= (index selection row) (: 0 u8)))))

  ;; ---- Bloom ----
  ;; Register-blocked: a key sets six bits of one word (Lang, Neumann, Kemper,
  ;; Boncz, "Performance-Optimal Filtering: Bloom Overtakes Cuckoo at High
  ;; Throughput", PVLDB 12(5), 2019). Its word takes the top bits of the
  ;; mixed hash, its bits the low 36, which stay apart up to 2^28 words.

  ;; 64 - log2(word_count): mixed >> shift is a word index.
  (fun rf_bloom_shift ((var word_count i64)) -> u64 (attrs inline)
    (block
      (var shift = (: 64 u64))
      (var c = word_count)
      (while (> c 1)
        (block
          (= c (>> c 1))
          (= shift (- shift (: 1 u64)))))
      (return shift)))

  (fun rf_bloom_word ((var shift u64) (var mixed u64)) -> i64 (attrs inline)
    (block
      (return (cast (>> mixed shift) i64))))

  (fun rf_bloom_mask ((var mixed u64)) -> u64 (attrs inline)
    (block
      (var mask = (: 0 u64))
      (var bit = 0)
      (while (< bit 6)
        (block
          (= mask (| mask (<< (: 1 u64)
                              (& (>> mixed (cast (* bit 6) u64)) (: 63 u64)))))
          (= bit (+ bit 1))))
      (return mask)))

  (fun rf_bloom_add
       ((var words <ptr u64>) (var shift u64)
        (var hashes <ptr u64>) (var selection <ptr u8>) (var count i64))
    (block
      (var row = 0)
      (while (< row count)
        (block
          (if (call rf_selected selection row)
            (block
              (var mixed = (call rf_mix (index hashes row)))
              (var word = (call rf_bloom_word shift mixed))
              (= words [word] (| (index words word) (call rf_bloom_mask mixed)))))
          (= row (+ row 1))))))

  ;; Filters of one size use the same bit positions, so they merge by OR.
  (fun rf_bloom_or
       ((var target <ptr u64>) (var source <ptr u64>) (var count i64))
    (block
      (var i = 0)
      (while (< i count)
        (block
          (= target [i] (| (index target i) (index source i)))
          (= i (+ i 1))))))

  (fun rf_bloom_popcount ((var words <ptr u64>) (var count i64)) -> i64
    (block
      (var bits = 0)
      (var i = 0)
      (while (< i count)
        (block
          (= bits (+ bits (call builtin::ctpop (index words i))))
          (= i (+ i 1))))
      (return bits)))

  ;; Halving a filter ORs words 2j and 2j + 1 into word j, where their keys
  ;; go at the next shift; the mask bits do not depend on the size.
  (fun rf_bloom_fold ((var words <ptr u64>) (var word_count i64))
    (block
      (var half = (// word_count 2))
      (var j = 0)
      (while (< j half)
        (block
          (= words [j] (| (index words (* j 2)) (index words (+ (* j 2) 1))))
          (= j (+ j 1))))))

  ;; The set bits of the half rf_bloom_fold would leave.
  (fun rf_bloom_fold_bits ((var words <ptr u64>) (var word_count i64)) -> i64
    (block
      (var half = (// word_count 2))
      (var bits = 0)
      (var j = 0)
      (while (< j half)
        (block
          (= bits (+ bits (call builtin::ctpop
                            (| (index words (* j 2)) (index words (+ (* j 2) 1))))))
          (= j (+ j 1))))
      (return bits)))

  ;; Prefetches the words of rows [begin, end). A prefetch does not wait for
  ;; its line, so the misses of all these rows overlap.
  (fun rf_bloom_prefetch
       ((var words <ptr u64>) (var shift u64) (var hashes <ptr u64>)
        (var begin i64) (var end i64))
    (block
      (var row = begin)
      (while (< row end)
        (block
          (var word = (call rf_bloom_word shift (call rf_mix (index hashes row))))
          (call builtin::prefetch (cast (+ (cast words i64) (* word 8)) <ptr u64>))
          (= row (+ row 1))))))

  ;; One word load per row and no branch on the data. A filter larger than
  ;; the core's cache misses it on about a third of the rows of a lineitem
  ;; scan, and a load-and-test loop waits for those misses one by one, so with
  ;; prefetch the words of a window of rows are prefetched before the window
  ;; is tested. The test ignores the selection, so that it stays a straight
  ;; loop: an unselected row's hash slot may hold any bits, is probed within
  ;; bounds, and rf_bloom_select drops its answer.
  (fun rf_bloom_probe
       ((var words <ptr u64>) (var shift u64) (var hashes <ptr u64>)
        (var selection <ptr u8>) (var output <ptr u8>) (var count i64)
        (var prefetch bool)) -> i64
    (block
      (var begin = 0)
      (while (< begin count)
        (block
          (var end = (+ begin 64))
          (if (> end count)
            (block (= end count)))
          (if prefetch
            (block (call rf_bloom_prefetch words shift hashes begin end)))
          (var row = begin)
          (while (< row end)
            (block
              (var mixed = (call rf_mix (index hashes row)))
              (var mask = (call rf_bloom_mask mixed))
              (var word = (index words (call rf_bloom_word shift mixed)))
              (var keep = (: 0 u8))
              (if (== (& word mask) mask)
                (block (= keep (: 1 u8))))
              (= output [row] keep)
              (= row (+ row 1))))
          (= begin end)))
      (return (call rf_bloom_select selection output count))))

  ;; Clears the answers of unselected rows; returns the number of kept rows.
  (fun rf_bloom_select
       ((var selection <ptr u8>) (var output <ptr u8>) (var count i64)) -> i64
    (block
      (var kept = 0)
      (var row = 0)
      (if (== (cast selection i64) (: 0 i64))
        (block
          (while (< row count)
            (block
              (= kept (+ kept (cast (index output row) i64)))
              (= row (+ row 1))))
          (return kept)))
      (while (< row count)
        (block
          (var keep = (index output row))
          (if (== (index selection row) (: 0 u8))
            (block (= keep (: 0 u8))))
          (= output [row] keep)
          (= kept (+ kept (cast keep i64)))
          (= row (+ row 1))))
      (return kept)))

  ;; ---- Keys ----

  ;; Sorts keys and drops repeats in place; returns the distinct count.
  ;; Scratch: order and order_work hold count entries each, counts 256,
  ;; sorted count.
  (fun rf_keys_sort_unique
       ((var keys <ptr u64>) (var count i64)
        (var order <ptr u32>) (var order_work <ptr u32>)
        (var counts <ptr u32>) (var sorted <ptr u64>)) -> i64
    (block
      (var i = 0)
      (while (< i count)
        (block
          (= order [i] (cast i u32))
          (= i (+ i 1))))
      (call radix_sort_indices keys order order_work counts count (: 64 i64) #f)
      (= i 0)
      (while (< i count)
        (block
          (= sorted [i] (index keys (cast (index order i) i64)))
          (= i (+ i 1))))
      (var unique = 0)
      (= i 0)
      (while (< i count)
        (block
          (var key = (index sorted i))
          (if (|| (== unique 0) (!= key (index keys (- unique 1))))
            (block
              (= keys [unique] key)
              (= unique (+ unique 1))))
          (= i (+ i 1))))
      (return unique)))

  ;; ---- Deduplicating set ----
  ;; A swiss table of raw hashes: ctrl holds capacity control bytes (128 =
  ;; empty, otherwise the low seven bits of the mixed hash) and slots the
  ;; hashes. Capacity is a power of two and a multiple of the swiss group
  ;; width. The caller keeps the table at most half full, so every probe
  ;; sequence meets an empty slot.

  ;; #t when hash was absent and is now stored.
  (fun rf_set_insert
       ((var ctrl <ptr u8>) (var slots <ptr u64>) (var capacity i64)
        (var hash u64)) -> bool
    (block
      (var mixed = (call rf_mix hash))
      (var group_shift = (call swiss_group_shift))
      (var num_groups = (>> capacity group_shift))
      (var group_mask = (- num_groups (: 1 i64)))
      (var h2 = (& mixed (: 127 u64)))
      (var g = (& (cast (>> mixed (: 7 u64)) i64) group_mask))
      (var step = 0)
      (var probes = 0)
      (while (< probes num_groups)
        (block
          (var group = (call swiss_group ctrl g))
          (var m = (call swiss_match group h2))
          (while (!= m (: 0 u64))
            (block
              (var slot = (+ (<< g group_shift) (call swiss_lowest_index m)))
              (if (== (index slots slot) hash)
                (block (return #f)))
              (= m (call swiss_clear_first m))))
          (var empty = (call swiss_match_empty group))
          (if (!= empty (: 0 u64))
            (block
              (var slot = (+ (<< g group_shift)
                             (call swiss_lowest_index empty)))
              (= slots [slot] hash)
              (= ctrl [slot] (cast h2 u8))
              (return #t)))
          (= step (+ step 1))
          (= g (& (+ g step) group_mask))
          (= probes (+ probes 1))))
      (return #f)))

  ;; Resets the set to exactly the given distinct keys.
  (fun rf_set_fill
       ((var ctrl <ptr u8>) (var slots <ptr u64>) (var capacity i64)
        (var keys <ptr u64>) (var count i64))
    (block
      (var i = 0)
      (while (< i capacity)
        (block
          (= ctrl [i] (: 128 u8))
          (= i (+ i 1))))
      (= i 0)
      (while (< i count)
        (block
          (var inserted = (call rf_set_insert ctrl slots capacity
                            (index keys i)))
          (= i (+ i 1))))))

  ;; ---- Bloom queues ----

  ;; Appends hash to the queue of its stripe. Returns that stripe when the
  ;; queue is now full, and -1 otherwise.
  (fun rf_queue
       ((var queues <ptr u64>) (var counts <ptr i64>) (var queue_rows i64)
        (var stripe_shift u64) (var shift u64) (var hash u64)) -> i64
       (attrs inline)
    (block
      (var word = (call rf_bloom_word shift (call rf_mix hash)))
      (var stripe = (>> word (cast stripe_shift i64)))
      (var used = (index counts stripe))
      (= queues [(+ (* stripe queue_rows) used)] hash)
      (= used (+ used 1))
      (= counts [stripe] used)
      (if (< used queue_rows)
        (block (return -1)))
      (return stripe)))

  ;; ---- Entry points ----

  ;; Adds the selected hashes to a producer's contribution. Returns the number
  ;; of rows consumed: all of them, unless state.Want asks for storage.
  (fun rf_build
       ((var state <ref RuntimeFilterBuild>) (var hashes <ptr u64>)
        (var selection <ptr u8>) (var count i64)) -> i64
    (block
      (var max_keys = (field state MaxKeys))
      (var keys = (field state Keys))
      (var row = 0)
      (field_assign state Want 0)
      (if (== (field state Mode) 0)
        (block
          (var limit = (* max_keys 2))
          (var used = (field state KeyCount))
          (while (&& (< row count) (< used limit))
            (block
              (if (call rf_selected selection row)
                (block
                  (= keys [used] (index hashes row))
                  (= used (+ used 1))))
              (= row (+ row 1))))
          (field_assign state KeyCount used)
          (if (< used limit)
            (block (return row)))
          (if (== (field state SetCapacity) 0)
            (block
              (field_assign state Want 1)
              (return row)))
          (var order = (field state SortOrder))
          (var order_work = (cast (+ (cast order i64) (* used 4)) <ptr u32>))
          (var counts = (cast (+ (cast order i64) (* used 8)) <ptr u32>))
          (= used (call rf_keys_sort_unique keys used order order_work counts
                    (field state SortKeys)))
          (field_assign state KeyCount used)
          (if (> used max_keys)
            (block
              (field_assign state Mode 2))
            (block
              (call rf_set_fill (field state SetCtrl) (field state SetSlots)
                (field state SetCapacity) keys used)
              (field_assign state Mode 1)))))
      (if (== (field state Mode) 1)
        (block
          (var ctrl = (field state SetCtrl))
          (var slots = (field state SetSlots))
          (var capacity = (field state SetCapacity))
          (var used = (field state KeyCount))
          (while (&& (< row count) (<= used max_keys))
            (block
              (if (call rf_selected selection row)
                (block
                  (var hash = (index hashes row))
                  (if (call rf_set_insert ctrl slots capacity hash)
                    (block
                      (= keys [used] hash)
                      (= used (+ used 1))))))
              (= row (+ row 1))))
          (field_assign state KeyCount used)
          (if (<= used max_keys)
            (block (return row)))
          (field_assign state Mode 2)))
      (var bloom_words = (field state BloomWords))
      (if (== (field state Mode) 2)
        (block
          (if (< bloom_words 0)
            (block
              (field_assign state Want 2)
              (return row)))))
      (if (== bloom_words 0)
        (block
          (field_assign state KeyCount 0)
          (field_assign state Mode 3)
          (return count)))
      (var queues = (field state Queues))
      (var counts = (field state QueueCounts))
      (var queue_rows = (field state QueueRows))
      (var stripe_shift = (cast (field state StripeShift) u64))
      (var shift = (call rf_bloom_shift bloom_words))
      (var stripe = -1)
      (if (== (field state Mode) 2)
        (block
          ;; The distinct keys go first, the last one first, so that KeyCount
          ;; counts the ones still to queue.
          (var left = (field state KeyCount))
          (while (> left 0)
            (block
              (= left (- left 1))
              (= stripe (call rf_queue queues counts queue_rows stripe_shift
                          shift (index keys left)))
              (if (>= stripe 0)
                (block
                  (field_assign state KeyCount left)
                  (field_assign state Want 3)
                  (field_assign state Stripe stripe)
                  (return row)))))
          (field_assign state KeyCount 0)
          (field_assign state Mode 3)))
      (while (< row count)
        (block
          (if (call rf_selected selection row)
            (block
              (= stripe (call rf_queue queues counts queue_rows stripe_shift
                          shift (index hashes row)))
              (if (>= stripe 0)
                (block
                  (field_assign state Want 3)
                  (field_assign state Stripe stripe)
                  (return (+ row 1))))))
          (= row (+ row 1))))
      (return count)))

  ;; Merges the contributions of every producer.
  (fun rf_publish
       ((var state <ref RuntimeFilterPublish>)
        (var partials <ptr RuntimeFilterPartial>) (var partial_count i64))
    (block
      (var bloom = (field state Bloom))
      (var bloom_words = (field state BloomWords))
      (var no_selection = (cast (: 0 i64) <ptr u8>))
      (field_assign state Kind 0)
      (if (== (field state BloomSeeded) 0)
        (block
          ;; Distinct keys are counted only up to the first one over MaxKeys,
          ;; which makes the filter a Bloom filter whatever the other keys are.
          (var max_keys = (field state MaxKeys))
          (var keys = (field state Keys))
          (var ctrl = (field state SetCtrl))
          (var slots = (field state SetSlots))
          (var capacity = (field state SetCapacity))
          (call rf_set_fill ctrl slots capacity keys 0)
          (var distinct = 0)
          (var i = 0)
          (while (&& (< i partial_count) (<= distinct max_keys))
            (block
              (var partial = (index partials i))
              (var partial_keys = (field partial Keys))
              (var partial_key_count = (field partial KeyCount))
              (var k = 0)
              (while (&& (< k partial_key_count) (<= distinct max_keys))
                (block
                  (var hash = (index partial_keys k))
                  (if (call rf_set_insert ctrl slots capacity hash)
                    (block
                      (= keys [distinct] hash)
                      (= distinct (+ distinct 1))))
                  (= k (+ k 1))))
              (= i (+ i 1))))
          ;; A word for two keys, 32 to 64 bits a key: about 0.04% false
          ;; positives at most, in 64 KiB for MaxKeys 16384.
          (if (<= distinct max_keys)
            (block
              (var size = 8)
              (while (< (* size 2) distinct)
                (block (= size (* size 2))))
              (call rf_bloom_add (field state Table) (call rf_bloom_shift size)
                keys no_selection distinct)
              (field_assign state TableSize size)
              (field_assign state ExactKeys distinct)
              (field_assign state Kind 1)
              (return)))
          (if (== bloom_words 0)
            (block (return)))))
      (var shift = (call rf_bloom_shift bloom_words))
      (var p = 0)
      (while (< p partial_count)
        (block
          (var partial = (index partials p))
          (call rf_bloom_or bloom (field partial Bloom)
            (field partial BloomWords))
          (call rf_bloom_add bloom shift (field partial Keys)
            no_selection (field partial KeyCount))
          (= p (+ p 1))))
      ;; The Bloom is sized from the build estimate; fold it while the half
      ;; keeps at most 3/8 of its bits set, about 12 bits a key.
      (var words = bloom_words)
      (var bits = (call rf_bloom_popcount bloom words))
      (var folding = #t)
      (while (&& folding (> words 8))
        (block
          (var half_bits = (call rf_bloom_fold_bits bloom words))
          (if (> (* half_bits 8) (* (// words 2) 192))
            (block (= folding #f))
            (block
              (call rf_bloom_fold bloom words)
              (= words (// words 2))
              (= bits half_bits)))))
      (field_assign state Kind 2)
      (field_assign state BloomWords words)
      (field_assign state BloomSetBits bits)))

  ;; Tests the selected hashes.
  (fun rf_probe
       ((var data <ref RuntimeFilterData>) (var hashes <ptr u64>)
        (var selection <ptr u8>) (var output <ptr u8>) (var count i64)) -> i64
    (block
      (return (call rf_bloom_probe (field data Words)
                (call rf_bloom_shift (field data WordCount))
                hashes selection output count
                (!= (field data Prefetch) 0)))))

  ;; Inserts count queued hashes into the Bloom words; C++ holds the lock of
  ;; their stripe.
  (fun rf_insert
       ((var words <ptr u64>) (var word_count i64) (var hashes <ptr u64>)
        (var count i64))
    (block
      (call rf_bloom_add words (call rf_bloom_shift word_count) hashes
        (cast (: 0 i64) <ptr u8>) count))))
