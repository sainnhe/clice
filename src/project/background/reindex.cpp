module clice;

import :project.background;

namespace clice {

void ReindexQueue::record(Fid id, ReindexReason reason, bool diagnostics) {
    record(id, reason, diagnostics, true);
}

void ReindexQueue::record(Fid id, ReindexReason reason, bool diagnostics, bool absorb_in_flight) {
    // A fresh place means any prior place was already consumed (or none
    // existed); a queued-and-unconsumed place makes this call a duplicate.
    bool was_in_flight = in_flight(id);
    bool fresh_place = queued_files.insert(id).second;
    auto existing = entries.find(id);

    if(absorb_in_flight && reason == ReindexReason::VariantLost && was_in_flight) {
        // No newer booking arrived after this attempt started: its result is
        // the variant's repair, so it may merge and finish the booking.
        queued_files.erase(id);
        existing->second.variant_seq = existing->second.seq;
        if(existing->second.reason != ReindexReason::ContentChanged) {
            existing->second.reason = ReindexReason::VariantLost;
        }
        existing->second.diagnostics = existing->second.diagnostics || diagnostics;
        return;
    }

    if(!fresh_place && existing != entries.end() && reason != ReindexReason::ContentChanged) {
        if(reason == ReindexReason::VariantLost &&
           existing->second.reason != ReindexReason::ContentChanged) {
            // A newer booking owns the repair. An older attempt, if any, is
            // now outdated because its inputs changed after it started.
            existing->second.reason = ReindexReason::VariantLost;
            existing->second.variant_seq = existing->second.seq;
        }
        existing->second.diagnostics = existing->second.diagnostics || diagnostics;
        return;
    }

    // Within one queued place ContentChanged is absorbing: a deps-only
    // cascade cannot downgrade a file whose own content already changed.
    // Across places it is not: a deps-only requeue after the previous place
    // was consumed is a new pending reindex of its own kind — the in-flight (or
    // finished) run already covers the earlier content change, and keeping
    // ContentChanged would suppress the file's index past that run.
    seq += 1;
    auto [it, inserted] =
        entries.try_emplace(id,
                            Entry{.reason = reason,
                                  .seq = seq,
                                  .content_seq = reason == ReindexReason::ContentChanged ? seq : 0,
                                  .variant_seq = reason == ReindexReason::VariantLost ? seq : 0});
    if(!inserted) {
        if(reason == ReindexReason::ContentChanged) {
            it->second.reason = ReindexReason::ContentChanged;
            it->second.content_seq = seq;
            it->second.variant_seq = 0;
            it->second.requeues = 0;
        } else if(reason == ReindexReason::VariantLost) {
            if(it->second.reason != ReindexReason::ContentChanged) {
                it->second.reason = ReindexReason::VariantLost;
                it->second.variant_seq = seq;
            }
        } else if(fresh_place) {
            it->second.reason = ReindexReason::DepsOnly;
        }
        it->second.seq = seq;
    }
    it->second.diagnostics = it->second.diagnostics || diagnostics;
    if(fresh_place) {
        order.push_back(id);
    }
}

void ReindexQueue::move_to_front(llvm::ArrayRef<Fid> files) {
    llvm::SmallDenseMap<Fid, std::size_t, 16> rank;
    for(auto [i, file]: views::enumerate(files)) {
        if(queued(file)) {
            rank.try_emplace(file, i);
            moved_files.insert(file);
        }
    }
    auto lead = [&](auto begin, auto end) {
        auto rest = ranges::stable_partition(begin, end, [&](Fid id) { return rank.contains(id); });
        ranges::sort(begin, rest.begin(), {}, [&](Fid id) { return rank.find(id)->second; });
    };
    lead(order.begin() + position, order.begin() + pass_end);
    lead(order.begin() + pass_end, order.end());
}

std::size_t ReindexQueue::begin_pass(llvm::function_ref<bool(Fid)> first) {
    auto rest = ranges::stable_partition(order.begin() + position, order.end(), [&](Fid id) {
        return moved_files.contains(id);
    });
    ranges::stable_partition(rest.begin(), order.end(), first);
    pass_end = order.size();
    return pass_end - position;
}

std::optional<ReindexQueue::TakenReindex> ReindexQueue::take_next() {
    while(position < pass_end) {
        auto id = order[position];
        position += 1;
        queued_files.erase(id);
        moved_files.erase(id);
        if(auto it = entries.find(id); it != entries.end()) {
            return TakenReindex{id, it->second.seq};
        }
    }
    return std::nullopt;
}

void ReindexQueue::end_pass() {
    pass_end = position;
    if(position < order.size()) {
        return;
    }
    // A pending reindex legitimately outlives the pass (one the graph
    // refused keeps its booking); a queued place must not.
    assert(queued_files.empty() && "a drained queue must leave no unconsumed place");
    order.clear();
    position = 0;
    pass_end = 0;
}

std::optional<ReindexQueue::TakenReindex> ReindexQueue::peek(Fid id) const {
    auto it = entries.find(id);
    if(it == entries.end()) {
        return std::nullopt;
    }
    return TakenReindex{id, it->second.seq};
}

void ReindexQueue::finish(const TakenReindex& taken) {
    auto it = entries.find(taken.id);
    if(it == entries.end()) {
        return;
    }
    if(it->second.seq == taken.seq) {
        entries.erase(it);
    } else if(it->second.variant_seq == taken.seq) {
        it->second.variant_seq = 0;
    }
}

bool ReindexQueue::outdated(const TakenReindex& taken) const {
    auto it = entries.find(taken.id);
    return it == entries.end() || it->second.content_seq > taken.seq ||
           it->second.variant_seq > taken.seq;
}

ReindexQueue::FailureDecision ReindexQueue::on_dispatch_failure(const TakenReindex& taken,
                                                                Failure failure) {
    // Only while the entry survives: a file removed from disk mid-flight
    // was cleared and has nothing to redo.
    auto it = entries.find(taken.id);
    if(it == entries.end()) {
        return FailureDecision::Dropped;
    }

    // A newer content or variant-repair booking owns the work: the failed
    // dispatch neither spends its budget nor requeues.
    if(it->second.content_seq > taken.seq || it->second.variant_seq > taken.seq) {
        return FailureDecision::Outdated;
    }

    if(failure == Failure::Crashed ||
       (failure == Failure::Lost && it->second.requeues >= max_requeues)) {
        // Giving up accepts the staleness, so clear the pending state
        // here rather than relying on the attempt's sequence-guarded
        // finish: a deps-only recording that arrived mid-flight bumped
        // the sequence number, and the guard would leave that downgraded entry
        // booked — a doomed retry that spends one more worker.
        clear(taken.id);
        return FailureDecision::GaveUp;
    }
    if(failure == Failure::Lost) {
        it->second.requeues += 1;
    }

    // Requeue with the reason this dispatch carried, not the entry's
    // current one; record() resets the budget on ContentChanged — right
    // for a user edit, wrong for this requeue of the same bytes — so
    // restore the entry afterwards.
    auto reason = it->second.content_seq == taken.seq   ? ReindexReason::ContentChanged
                  : it->second.variant_seq == taken.seq ? ReindexReason::VariantLost
                                                        : it->second.reason;
    auto requeues = it->second.requeues;
    record(taken.id, reason, false, false);
    entries.find(taken.id)->second.requeues = requeues;
    return FailureDecision::Requeued;
}

}  // namespace clice
