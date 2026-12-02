----------------------------- MODULE HullWaiter -----------------------------
(***************************************************************************)
(* The lifecycle of one hull.waiter() (docs/design/gateway_server_gaps.md *)
(* D3): single consumer, single resolution.                                *)
(*                                                                         *)
(* A wait parks with a deadline timer of its own; when the deadline fires  *)
(* the wait ends (woken: false) and the waiter may wait again. Deadline    *)
(* timers are identified by the wait they belong to (gen): a timer from an *)
(* earlier wait that fires during a later one is stale and changes        *)
(* nothing. A wake before any wait is latched. A wake while a wait is      *)
(* parked is accepted at once and delivered later, by a 0 ms timer        *)
(* (Resume); in between, the waiter can be cancelled, and the value then   *)
(* goes to the waiter's onUndelivered callback, which is also deferred     *)
(* (NotifyUndelivered). This model covers the VALUE: NotifyUndelivered is  *)
(* the callback being called with it. Whether the callback then succeeds   *)
(* is the application's concern (GatewayQueue.tla models a failing one).   *)
(*                                                                         *)
(* Teardown ends everything without any notification: values held then    *)
(* are counted in `torn`, the one exception to resolution.                 *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS MaxWaits, MaxRefused

States == {"idle", "waiting", "latched", "pending", "delivered", "dead"}

VARIABLES
    st,          \* the waiter's state
    gen,         \* how many waits have started (the current wait's id)
    timers,      \* ids of deadline timers armed (cancellable)
    fired,       \* ids of deadline timers that expired and are dispatched but not yet
                 \* run: in the loop's firing batch, too late to cancel
    held,        \* 1 while the runtime holds an accepted value (latched or pending)
    accepted,    \* wakes accepted (counted, so a second acceptance shows)
    delivered,   \* values handed to the waiting code
    queued,      \* an onUndelivered call queued, holding the value
    returned,    \* values handed to onUndelivered
    torn,        \* values dropped by teardown
    early,       \* 1 if a wait was ended by a deadline that was not its own
    down,        \* 1 once teardown ran
    refused      \* wakes refused (the caller kept its value); bounded for TLC

vars == <<st, gen, timers, fired, held, accepted, delivered, queued, returned, torn,
          early, down, refused>>

TypeOK ==
    /\ st \in States /\ gen \in 0..MaxWaits /\ timers \subseteq 1..MaxWaits /\ fired \subseteq 1..MaxWaits
    /\ held \in 0..1 /\ accepted \in 0..2 /\ delivered \in 0..2
    /\ queued \in 0..1 /\ returned \in 0..1 /\ torn \in 0..1
    /\ early \in 0..1 /\ down \in 0..1 /\ refused \in 0..MaxRefused

Init ==
    /\ st = "idle" /\ gen = 0 /\ timers = {} /\ fired = {} /\ held = 0 /\ accepted = 0
    /\ delivered = 0 /\ queued = 0 /\ returned = 0 /\ torn = 0
    /\ early = 0 /\ down = 0 /\ refused = 0

Up == down = 0

(* wait(timeoutMs): park with a fresh deadline; a latched value is delivered
   at once (no park, no timer). *)
Wait ==
    /\ Up
    /\ \/ /\ st = "idle" /\ gen < MaxWaits
          /\ st' = "waiting" /\ gen' = gen + 1 /\ timers' = timers \cup {gen + 1}
          /\ UNCHANGED <<fired, held, accepted, delivered, queued, returned, torn, early, down, refused>>
       \/ /\ st = "latched"
          /\ st' = "delivered" /\ held' = 0 /\ delivered' = delivered + 1
          /\ UNCHANGED <<gen, timers, fired, accepted, queued, returned, torn, early, down, refused>>

(* Deadline timer g expires: the loop takes it into its firing batch. From
   here a cancel cannot stop it; it will run (Deliver) later. *)
Expire(g) ==
    /\ Up /\ g \in timers
    /\ timers' = timers \ {g} /\ fired' = fired \cup {g}
    /\ st' = IF st = "waiting" /\ g = gen THEN "idle" ELSE st
    /\ UNCHANGED <<gen, held, accepted, delivered, queued, returned, torn, early, down, refused>>

(* The expired timer runs. It ends the wait only if that wait is still the
   parked one (its id is current and nothing resolved it meanwhile); a
   timer whose wait was woken, cancelled or replaced is stale and does
   nothing. *)
Deliver(g) ==
    /\ Up /\ g \in fired
    /\ fired' = fired \ {g}
    /\ IF st = "waiting"
       THEN st' = "idle"
       ELSE UNCHANGED st
    /\ early' = IF st = "waiting" /\ g # gen /\ st' = "idle" THEN 1 ELSE early
    /\ UNCHANGED <<gen, timers, held, accepted, delivered, queued, returned, torn, down, refused>>

(* wake(value): accepted once, while the waiter can still receive; else it
   returns false and the caller keeps the value. Accepting a wake cancels
   the parked wait's deadline timer. *)
Wake ==
    /\ Up
    /\ \/ /\ accepted = 0 /\ st \in {"idle", "waiting"}
          /\ st' = IF st = "idle" THEN "latched" ELSE "pending"
          /\ timers' = IF st = "waiting" THEN timers \ {gen} ELSE timers
          /\ held' = 1 /\ accepted' = accepted + 1
          /\ UNCHANGED <<gen, fired, delivered, queued, returned, torn, early, down, refused>>
       \/ /\ (accepted >= 1 \/ st = "dead") /\ refused < MaxRefused
          /\ refused' = refused + 1
          /\ UNCHANGED <<st, gen, timers, fired, held, accepted, delivered, queued, returned, torn, early, down>>

(* The wake's 0 ms timer runs the parked continuation with the value. *)
Resume ==
    /\ Up /\ st = "pending"
    /\ st' = "delivered" /\ held' = 0 /\ delivered' = delivered + 1
    /\ UNCHANGED <<gen, timers, fired, accepted, queued, returned, torn, early, down, refused>>

(* The waiter dies before it got its value (its request aborted or failed,
   close(), collected while latched). Cancellation is committed here: the
   deadline timer is cancelled, a held value moves to onUndelivered. *)
Cancel ==
    /\ Up /\ st \in {"idle", "waiting", "latched", "pending"}
    /\ st' = "dead" /\ held' = 0 /\ queued' = queued + held
    /\ timers' = IF st = "waiting" THEN timers \ {gen} ELSE timers
    /\ UNCHANGED <<gen, fired, accepted, delivered, returned, torn, early, down, refused>>

(* The deferred onUndelivered call is made with the value. *)
NotifyUndelivered ==
    /\ Up /\ queued = 1
    /\ queued' = 0 /\ returned' = returned + 1
    /\ UNCHANGED <<st, gen, timers, fired, held, accepted, delivered, torn, early, down, refused>>

(* Teardown: timers and queued notifications are dropped, nothing runs. *)
Teardown ==
    /\ Up
    /\ down' = 1 /\ timers' = {} /\ fired' = {} /\ torn' = held + queued /\ held' = 0 /\ queued' = 0
    /\ UNCHANGED <<st, gen, accepted, delivered, returned, early, refused>>

Next == Wait \/ (\E g \in 1..MaxWaits : Expire(g) \/ Deliver(g)) \/ Wake \/ Resume
        \/ Cancel \/ NotifyUndelivered \/ Teardown

(* Fairness: only the runtime's own deferred steps are fair (the 0 ms
   delivery timer, the deferred notification, a deadline timer once armed
   expiring and, once expired, running).
   The application's steps (Wait, Wake), the world's (Cancel) and Teardown
   are not. *)
Spec == Init /\ [][Next]_vars
        /\ WF_vars(Resume) /\ WF_vars(NotifyUndelivered)
        /\ \A g \in 1..MaxWaits : WF_vars(Expire(g)) /\ WF_vars(Deliver(g))

Conservation     == accepted = delivered + returned + queued + held + torn
SingleResolution == accepted <= 1
AtMostOnce       == delivered + returned <= 1
NoDeliverToDead  == st = "dead" => delivered = 0
HeldMatchesState == (down = 0) => ((held = 1) <=> (st \in {"latched", "pending"}))
NoStaleDeadline  == early = 0
TornOnlyAtTeardown == torn = 1 => down = 1
(* A wait starts only from idle, and a parked wait ends only by its own
   deadline running, a wake or a cancel; so no expired timer of an EARLIER
   wait can be outstanding while a later wait is parked. *)
FiredIsCurrent == \A g \in fired : g = gen
(* Terminal states stay terminal. *)
Final == [][/\ (st = "dead" => st' = "dead")
            /\ (st = "delivered" => st' = "delivered")]_vars

(* An accepted, pending value reaches the code or onUndelivered unless the
   process is torn down first; a parked wait ends (by its deadline, a wake
   or a cancel) unless torn down. *)
EventuallyResolved == (st = "pending") ~> (delivered = 1 \/ returned = 1 \/ down = 1)
QueuedNotified     == (queued = 1) ~> (returned = 1 \/ down = 1)
WaitEnds           == (st = "waiting") ~> (st # "waiting" \/ down = 1)
=============================================================================
