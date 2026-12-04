---------------------------- MODULE GatewayQueue ----------------------------
(***************************************************************************)
(* The gateway's admission ledger and queue on hull.waiter(), req.signal   *)
(* and req.state (docs/design/gateway_server_gaps.md §5): an APPLICATION   *)
(* pattern, not Hull code. Hull holds no inference resource.              *)
(*                                                                         *)
(* The ledger is keyed by SLOT: owner[s] is the request the slot is        *)
(* reserved for, or NoOne. Every transfer is ONE assignment of owner[s]    *)
(* (Release): the only step that must be atomic, and one a budget trip or *)
(* an exception cannot split (a single property store on a preallocated   *)
(* slot record; nothing is allocated). Everything else is recoverable:     *)
(*  - Release can be interrupted BEFORE the assignment (nothing changed;  *)
(*    a later attempt or the sweep repeats it) or AFTER it, before the     *)
(*    wake hint is sent (LoseHint): the offered request finds its slot by  *)
(*    polling the ledger on its next wait timeout (Claim);                 *)
(*  - tickets are never popped before the assignment: a ticket leaves the  *)
(*    queue only when its owner claims, and dead tickets are skipped;      *)
(*  - every fast path (the handler's own release, onabort, onUndelivered)  *)
(*    can fail or never run: the sweep releases every slot whose owner's   *)
(*    req.state is not "active" (Release's guard).                         *)
(* A slot is never reclaimed while its owner may still execute (req.state  *)
(* "active", including after an early stream close).                       *)
(*                                                                         *)
(* Teardown is not modelled: the ledger is process memory.                 *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS Req, Slots, NoOne

ASSUME NoOne \notin Req /\ Slots # {}

Phases == {"init", "queued", "run", "done", "gone"}

VARIABLES
    sel,    \* sel[s]: the ticket popped for slot s, not yet assigned
    ph,     \* ph[r]; "done"/"gone" = req.state no longer "active"
    owner,  \* owner[s] \in Req \cup {NoOne}: the ledger
    q,      \* ticket FIFO (a ticket leaves only when its owner claims)
    pend,   \* requests whose wake hint the releaser has yet to send
    hint    \* hint[r] = 1: a wake was delivered to r's waiter

vars == <<sel, ph, owner, q, pend, hint>>

Owns(r)     == \E s \in Slots : owner[s] = r
Ended(r)    == ph[r] \in {"done", "gone"}
InQ(r)      == \E i \in 1..Len(q) : q[i] = r
Candidates  == SelectSeq(q, LAMBDA x : ph[x] = "queued" /\ ~Owns(x))

TypeOK ==
    /\ ph \in [Req -> Phases] /\ owner \in [Slots -> Req \cup {NoOne}]
    /\ pend \subseteq Req /\ hint \in [Req -> 0..1]

Init ==
    /\ ph = [r \in Req |-> "init"] /\ owner = [s \in Slots |-> NoOne]
    /\ q = <<>> /\ pend = {} /\ hint = [r \in Req |-> 0] /\ sel = [s \in Slots |-> NoOne]

Arrive(r) ==
    /\ ph[r] = "init"
    /\ IF (\E s \in Slots : owner[s] = NoOne) /\ Len(SelectSeq(q, LAMBDA x : ph[x] = "queued")) = 0
       THEN LET s == CHOOSE s \in Slots : owner[s] = NoOne IN
            /\ owner' = [owner EXCEPT ![s] = r] /\ ph' = [ph EXCEPT ![r] = "run"] /\ q' = q
       ELSE /\ ph' = [ph EXCEPT ![r] = "queued"] /\ q' = Append(q, r) /\ owner' = owner
    /\ UNCHANGED <<pend, hint, sel>>

(* THE atomic step: hand slot s from an ended owner to the first live,
   slot-less ticket, or free it. One assignment of owner[s]. The wake hint
   is queued for the releaser to send next (Hint / LoseHint). *)
Release(s) ==
    /\ owner[s] \in Req /\ Ended(owner[s])
    /\ sel[s] = NoOne
    /\ IF Len(Candidates) > 0
       THEN LET h == Head(Candidates) IN
            /\ sel' = [sel EXCEPT ![s] = h] /\ q' = SelectSeq(q, LAMBDA x : x # h)
            /\ UNCHANGED <<owner, pend>>
       ELSE /\ owner' = [owner EXCEPT ![s] = NoOne] /\ UNCHANGED <<pend, sel, q>>
    /\ UNCHANGED <<ph, hint>>
Assign(s) ==
    /\ sel[s] # NoOne
    /\ owner' = [owner EXCEPT ![s] = sel[s]] /\ pend' = pend \cup {sel[s]} /\ sel' = [sel EXCEPT ![s] = NoOne]
    /\ UNCHANGED <<ph, q, hint>>
Interrupt(s) ==
    /\ sel[s] # NoOne /\ sel' = [sel EXCEPT ![s] = NoOne]
    /\ UNCHANGED <<ph, owner, q, pend, hint>>

(* The releaser's continuation sends the wake (accepted, delivered later),
   or is interrupted first (exception, budget trip) and the hint is lost. *)
Hint(r) ==
    /\ r \in pend /\ pend' = pend \ {r}
    /\ hint' = IF ph[r] = "queued" THEN [hint EXCEPT ![r] = 1] ELSE hint
    /\ UNCHANGED <<ph, owner, q, sel>>
LoseHint(r) ==
    /\ r \in pend /\ pend' = pend \ {r}
    /\ UNCHANGED <<ph, owner, q, hint, sel>>

(* A queued request finds a slot offered to it: on its wake, or by polling
   the ledger when its wait times out. It claims it and leaves the queue. *)
Claim(r) ==
    /\ ph[r] = "queued" /\ Owns(r)
    /\ ph' = [ph EXCEPT ![r] = "run"] /\ hint' = [hint EXCEPT ![r] = 0]
    /\ q' = SelectSeq(q, LAMBDA x : x # r)
    /\ UNCHANGED <<owner, pend, sel>>

Finish(r) ==
    /\ ph[r] = "run" /\ ph' = [ph EXCEPT ![r] = "done"]
    /\ UNCHANGED <<owner, q, pend, hint, sel>>

(* The world: a hangup (aborted) or a failed run. Either way req.state is no
   longer "active"; any notification may fail, so none is relied on. *)
End(r) ==
    /\ ph[r] \in {"queued", "run"} /\ ph' = [ph EXCEPT ![r] = "gone"]
    /\ UNCHANGED <<owner, q, pend, hint, sel>>

Next ==
    \/ \E r \in Req : Arrive(r) \/ Hint(r) \/ LoseHint(r) \/ Claim(r) \/ Finish(r) \/ End(r)
    \/ \E s \in Slots : Release(s) \/ Assign(s) \/ Interrupt(s)

(* Liveness assumptions (weak fairness):
   - requests arrive; a running one finishes unless it ends (the relay's
     deadlines guarantee that); a request with an offered slot eventually
     claims it - its wait times out and it polls, so no wake is needed;
   - Release of an ended owner's slot is eventually performed: the sweep
     timer keeps running and a pass completes (fast paths are not assumed);
   - the releaser's continuation either sends or loses the hint.
   End is the world's choice and is not fair. *)
Spec == Init /\ [][Next]_vars
        /\ \A r \in Req : WF_vars(Arrive(r)) /\ WF_vars(Claim(r)) /\ WF_vars(Finish(r))
                          /\ WF_vars(Hint(r) \/ LoseHint(r))
        /\ \A s \in Slots : WF_vars(Release(s)) /\ WF_vars(Assign(s) \/ Interrupt(s))

Done == \A r \in Req : Ended(r) /\ \A s \in Slots : owner[s] = NoOne

(* A request holds at most one slot; a running request holds one. *)
OneSlotEach == \A r \in Req : Cardinality({s \in Slots : owner[s] = r}) <= 1
RunOwns     == \A r \in Req : ph[r] = "run" => Owns(r)
(* A slot is never taken from a request that may still execute. *)
NoReclaimLive == [][\A s \in Slots :
                      (owner[s] \in Req /\ ~Ended(owner[s])) => owner'[s] = owner[s]]_vars
NoResurrect   == [][\A r \in Req : Ended(r) => ph'[r] = ph[r]]_vars

Terminates   == <>Done
AllFreeAtEnd == [](Done => \A s \in Slots : owner[s] = NoOne)
=============================================================================
