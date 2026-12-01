---------------------------- MODULE GatewayQueue ----------------------------
(***************************************************************************)
(* The gateway's admission queue on hull.waiter(), req.signal and          *)
(* req.state (docs/design/gateway_server_gaps.md D2, D3, §5): an           *)
(* APPLICATION pattern, not Hull code. Hull provides no inference          *)
(* resource; the gateway keeps its own reservation ledger.                 *)
(*                                                                         *)
(* The ledger is authoritative: res[r] says whether r has a slot offered   *)
(* (handed over by wake, not yet claimed) or held. Release(r) is           *)
(* idempotent: it frees r's entry if there is one and hands the slot on.   *)
(* The fast paths are best effort: onUndelivered (a woken request died     *)
(* before resuming) and onabort (a running request's client hung up) call  *)
(* Release, but either can fail (throw, trip its budget) and a failed run  *)
(* gets no notification at all. Recovery: a periodic sweep releases every  *)
(* entry whose owner has ended (req.state is not "active").               *)
(*                                                                         *)
(* Teardown is not modelled: the ledger is process memory and ends with   *)
(* the process.                                                            *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS Req, C          \* requests; inference slots (C >= 1)

ASSUME C \in Nat /\ C >= 1

Phases == {"init", "queued", "pending", "run", "done", "gone"}
Entry  == {"none", "offered", "held"}

VARIABLES
    ph,     \* ph[r]: the request's phase; "done"/"gone" = req.state not "active"
    q,      \* the FIFO of tickets (dead ones skipped lazily)
    free,   \* unreserved slots
    res,    \* res[r]: r's ledger entry
    und,    \* und[r] = 1: r's onUndelivered call is queued
    ab      \* ab[r] = 1: r's onabort call is queued

vars == <<ph, q, free, res, und, ab>>

Live(phX, s) == SelectSeq(s, LAMBDA x : phX[x] = "queued")

TypeOK ==
    /\ ph \in [Req -> Phases] /\ free \in 0..C /\ res \in [Req -> Entry]
    /\ und \in [Req -> 0..1] /\ ab \in [Req -> 0..1]

Init ==
    /\ ph = [r \in Req |-> "init"] /\ q = <<>> /\ free = C
    /\ res = [r \in Req |-> "none"]
    /\ und = [r \in Req |-> 0] /\ ab = [r \in Req |-> 0]

(* Release r's entry (no-op if it has none), then hand the slot to the first
   live ticket - its wake is accepted, the slot is offered to it - or free
   it. Wakes to dead waiters return false; their tickets are dropped. *)
Release(r, phX) ==
    IF res[r] = "none"
    THEN /\ ph' = phX /\ (free' = IF free < C THEN free + 1 ELSE free) /\ UNCHANGED <<q, res>>
    ELSE LET live == Live(phX, q) IN
         IF Len(live) > 0
         THEN LET h == Head(live) IN
              /\ q' = Tail(live)
              /\ ph' = [phX EXCEPT ![h] = "pending"]
              /\ res' = [res EXCEPT ![r] = "none", ![h] = "offered"]
              /\ free' = free
         ELSE /\ q' = <<>> /\ ph' = phX
              /\ res' = [res EXCEPT ![r] = "none"]
              /\ free' = free + 1

Arrive(r) ==
    /\ ph[r] = "init"
    /\ IF free > 0 /\ Len(Live(ph, q)) = 0
       THEN /\ ph' = [ph EXCEPT ![r] = "run"] /\ res' = [res EXCEPT ![r] = "held"]
            /\ free' = free - 1 /\ q' = q
       ELSE /\ ph' = [ph EXCEPT ![r] = "queued"] /\ q' = Append(q, r)
            /\ UNCHANGED <<free, res>>
    /\ UNCHANGED <<und, ab>>

(* The wake's delivery runs the woken request: it claims its offered slot. *)
Resume(r) ==
    /\ ph[r] = "pending"
    /\ ph' = [ph EXCEPT ![r] = "run"]
    /\ res' = [res EXCEPT ![r] = "held"]
    /\ UNCHANGED <<q, free, und, ab>>

Finish(r) ==
    /\ ph[r] = "run"
    /\ Release(r, [ph EXCEPT ![r] = "done"])
    /\ UNCHANGED <<und, ab>>

(* The client hangs up: Hull commits the abort and queues the notifications
   (onUndelivered if a value was handed over and not delivered, onabort).
   The ledger is the application's: nothing is released here. *)
Hangup(r) ==
    /\ ph[r] \in {"queued", "pending", "run"}
    /\ ph' = [ph EXCEPT ![r] = "gone"]
    /\ und' = IF ph[r] = "pending" THEN [und EXCEPT ![r] = 1] ELSE und
    /\ ab'  = IF ph[r] \in {"pending", "run"} THEN [ab EXCEPT ![r] = 1] ELSE ab
    /\ UNCHANGED <<q, free, res>>

(* The run fails (uncatchable error, budget, held transaction): req.state
   becomes "failed"; no notification is sent. *)
Fail(r) ==
    /\ ph[r] \in {"pending", "run"}
    /\ ph' = [ph EXCEPT ![r] = "gone"]
    /\ UNCHANGED <<q, free, res, und, ab>>

(* A queued notification runs: the callback releases r (OK), or it throws
   or trips its budget before releasing (Fail). Either way it is consumed. *)
NotifyOK(r) ==
    /\ und[r] + ab[r] > 0
    /\ und' = [und EXCEPT ![r] = 0] /\ ab' = [ab EXCEPT ![r] = 0]
    /\ Release(r, ph)
NotifyFail(r) ==
    /\ und[r] + ab[r] > 0
    /\ und' = [und EXCEPT ![r] = 0] /\ ab' = [ab EXCEPT ![r] = 0]
    /\ UNCHANGED <<ph, q, free, res>>

(* The recovery sweep (a timer): release an entry whose owner has ended. *)
Sweep(r) ==
    /\ res[r] # "none" /\ ph[r] \in {"done", "gone"}
    /\ Release(r, ph)
    /\ UNCHANGED <<und, ab>>

Next == \E r \in Req :
    Arrive(r) \/ Resume(r) \/ Finish(r) \/ Hangup(r) \/ Fail(r)
    \/ NotifyOK(r) \/ NotifyFail(r) \/ Sweep(r)

(* Liveness assumptions (each is a WF below):
   - every request arrives, and a running one finishes (the relay's own
     deadlines guarantee it) unless it hangs up or fails;
   - the runtime delivers a wake (Resume) and runs queued notifications
     (NotifyOK \/ NotifyFail: the call happens; its success is NOT assumed);
   - the sweep timer keeps running and a sweep pass completes.
   Hangup and Fail are the world's choice, not assumed. *)
Spec == Init /\ [][Next]_vars
        /\ \A r \in Req : /\ WF_vars(Arrive(r)) /\ WF_vars(Resume(r)) /\ WF_vars(Finish(r))
                          /\ WF_vars(NotifyOK(r) \/ NotifyFail(r)) /\ WF_vars(Sweep(r))

Done == \A r \in Req : ph[r] \in {"done", "gone"} /\ res[r] = "none"
                       /\ und[r] = 0 /\ ab[r] = 0

(* The ledger accounts for every slot: never lost, never invented. *)
SlotConservation == free + Cardinality({r \in Req : res[r] # "none"}) = C
(* Never more requests running or about to run than slots. *)
NoOverAdmit == Cardinality({r \in Req : ph[r] \in {"pending", "run"}}) <= C
(* A live request that runs or was woken has its entry. *)
LiveHasEntry == \A r \in Req : ph[r] \in {"pending", "run"} => res[r] # "none"
(* An ended request never comes back. *)
NoResurrect == [][\A r \in Req : ph[r] \in {"done", "gone"} => ph'[r] = ph[r]]_vars

Terminates   == <>Done
AllFreeAtEnd == [](Done => free = C)
=============================================================================
