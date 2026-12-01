---------------------------- MODULE GatewayQueue ----------------------------
(***************************************************************************)
(* The gateway's admission queue built on hull.waiter() and req.signal     *)
(* (docs/design/gateway_server_gaps.md D2, D3): an APPLICATION pattern,    *)
(* not Hull code. It shows that the primitives let the gateway keep every  *)
(* inference slot accounted for when a request hangs up at any point - in *)
(* particular after a finishing request handed it a slot by wake() and     *)
(* before its continuation ran (the slot then comes back through the       *)
(* waiter's onUndelivered callback).                                      *)
(*                                                                         *)
(* Runtime behaviour modelled (from HullWaiter): a wake to a live waiter   *)
(* is accepted and delivered later (Resume); a wake to a dead one is       *)
(* refused, and the releaser tries the next ticket; a hangup commits the   *)
(* cancellation first (the waiter dies, a held value moves to its          *)
(* onUndelivered notification) and notifies later (OnAbort, Notify).       *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS Req, C          \* requests; inference slots (C >= 1)

ASSUME C \in Nat /\ C >= 1

Phases == {"init", "queued", "pending", "run", "done", "gone"}

VARIABLES
    ph,     \* ph[r]: the request's phase
    q,      \* the FIFO of tickets (requests that queued; dead ones skipped lazily)
    free,   \* unreserved slots
    held,   \* held[r] = 1: r's slot (pending in its waiter, or running)
    ret,    \* ret[r] = 1: r's onUndelivered notification is queued, holding a slot
    ab      \* ab[r] = 1: r's onabort is queued, holding r's running slot

vars == <<ph, q, free, held, ret, ab>>

Live(s) == SelectSeq(s, LAMBDA x : ph[x] = "queued")

TypeOK ==
    /\ ph \in [Req -> Phases]
    /\ free \in 0..C
    /\ held \in [Req -> 0..1] /\ ret \in [Req -> 0..1] /\ ab \in [Req -> 0..1]

Init ==
    /\ ph = [r \in Req |-> "init"]
    /\ q = <<>>
    /\ free = C
    /\ held = [r \in Req |-> 0] /\ ret = [r \in Req |-> 0] /\ ab = [r \in Req |-> 0]

(* Hand one released slot on: wake the first live ticket (wakes to dead
   waiters return false and their tickets are dropped), or free it. Used by
   every action that gives a slot back, so its result is the rest of that
   action's next state for ph, q, free, held. *)
Release(phX, heldX) ==
    LET live == SelectSeq(q, LAMBDA x : phX[x] = "queued")
    IN  IF Len(live) > 0
        THEN LET h == Head(live) IN
             /\ q' = Tail(live)
             /\ ph' = [phX EXCEPT ![h] = "pending"]
             /\ held' = [heldX EXCEPT ![h] = 1]
             /\ free' = free
        ELSE /\ q' = <<>>
             /\ ph' = phX
             /\ held' = heldX
             /\ free' = free + 1

Arrive(r) ==
    /\ ph[r] = "init"
    /\ IF free > 0 /\ Len(Live(q)) = 0
       THEN /\ ph' = [ph EXCEPT ![r] = "run"] /\ held' = [held EXCEPT ![r] = 1]
            /\ free' = free - 1 /\ q' = q
       ELSE /\ ph' = [ph EXCEPT ![r] = "queued"] /\ q' = Append(q, r)
            /\ UNCHANGED <<free, held>>
    /\ UNCHANGED <<ret, ab>>

(* The wake's 0 ms timer runs the woken request's continuation. *)
Resume(r) ==
    /\ ph[r] = "pending"
    /\ ph' = [ph EXCEPT ![r] = "run"]
    /\ UNCHANGED <<q, free, held, ret, ab>>

Finish(r) ==
    /\ ph[r] = "run"
    /\ Release([ph EXCEPT ![r] = "done"], [held EXCEPT ![r] = 0])
    /\ UNCHANGED <<ret, ab>>

(* The client hangs up. Hull commits the cancellation now (the waiter dies;
   a slot handed to it moves to its onUndelivered notification) and defers
   the notifications. A queued request holds nothing; its ticket is skipped. *)
Hangup(r) ==
    /\ ph[r] \in {"queued", "pending", "run"}
    /\ ph' = [ph EXCEPT ![r] = "gone"]
    /\ held' = [held EXCEPT ![r] = 0]
    /\ ret' = IF ph[r] = "pending" THEN [ret EXCEPT ![r] = 1] ELSE ret
    /\ ab'  = IF ph[r] = "run"     THEN [ab  EXCEPT ![r] = 1] ELSE ab
    /\ UNCHANGED <<q, free>>

(* The waiter's onUndelivered(value) entry: the gateway releases the slot. *)
Notify(r) ==
    /\ ret[r] = 1
    /\ ret' = [ret EXCEPT ![r] = 0]
    /\ Release(ph, held)
    /\ UNCHANGED ab

(* req.signal.onabort of a running request: the gateway releases its slot. *)
OnAbort(r) ==
    /\ ab[r] = 1
    /\ ab' = [ab EXCEPT ![r] = 0]
    /\ Release(ph, held)
    /\ UNCHANGED ret

Next == \E r \in Req :
    Arrive(r) \/ Resume(r) \/ Finish(r) \/ Hangup(r) \/ Notify(r) \/ OnAbort(r)

Done == \A r \in Req : ph[r] \in {"done", "gone"} /\ ret[r] = 0 /\ ab[r] = 0

(* Hangup is the world's choice (not fair); every other step is. *)
Spec == Init /\ [][Next]_vars
        /\ \A r \in Req : WF_vars(Arrive(r)) /\ WF_vars(Resume(r)) /\ WF_vars(Finish(r))
                          /\ WF_vars(Notify(r)) /\ WF_vars(OnAbort(r))

Sum(f) == LET S[R \in SUBSET Req] ==
                 IF R = {} THEN 0 ELSE LET x == CHOOSE x \in R : TRUE IN f[x] + S[R \ {x}]
          IN S[Req]

(* No slot is ever lost or invented. *)
SlotConservation == free + Sum(held) + Sum(ret) + Sum(ab) = C
(* Never more running or about to run than slots. *)
NoOverAdmit == Cardinality({r \in Req : ph[r] \in {"pending", "run"}}) <= C
(* A slot is held only by a request that can still use it. *)
HeldOnlyLive == \A r \in Req : held[r] = 1 => ph[r] \in {"pending", "run"}

(* A request that hung up or finished never comes back (no slot is handed
   to a dead ticket). *)
NoResurrect == [][\A r \in Req : ph[r] \in {"done", "gone"} => ph'[r] = ph[r]]_vars

(* Every request ends, and then every slot is free again. *)
Terminates == <>Done
AllFreeAtEnd == [](Done => free = C)
=============================================================================
