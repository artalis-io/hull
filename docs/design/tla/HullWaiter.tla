----------------------------- MODULE HullWaiter -----------------------------
(***************************************************************************)
(* The lifecycle of one hull.waiter() (docs/design/gateway_server_gaps.md *)
(* D3): single consumer, single resolution.                                *)
(*                                                                         *)
(* A wait parks; a timeout ends the wait and the waiter can wait again;    *)
(* a wake hands a value over once. A wake before any wait is latched. A    *)
(* wake while a wait is parked is accepted at once but delivered later, by *)
(* a 0 ms timer (Resume): between the two the waiter can be cancelled (its *)
(* request hung up, its run died, it was closed), and the value must then  *)
(* go to the waiter's onUndelivered callback instead. That callback is     *)
(* deferred too (NotifyUndelivered).                                       *)
(*                                                                         *)
(* Checked: every accepted value is delivered or reported undelivered,     *)
(* exactly once (Conservation, AtMostOnce, EventuallyResolved); nothing is *)
(* delivered to a cancelled waiter; a wake is refused (the caller keeps    *)
(* its value) once a value was accepted or the waiter is dead.             *)
(***************************************************************************)
EXTENDS Naturals

States == {"idle", "waiting", "latched", "pending", "delivered", "dead"}

VARIABLES
    st,          \* the waiter's state
    held,        \* 1 while the runtime holds an accepted value (latched or pending)
    accepted,    \* wakes accepted (counted, so a second acceptance shows)
    delivered,   \* values handed to the waiting code
    queued,      \* an onUndelivered notification queued, holding the value
    returned,    \* values handed to onUndelivered
    refused      \* wakes refused (the caller kept its value); bounded for TLC

vars == <<st, held, accepted, delivered, queued, returned, refused>>

MaxRefused == 2

TypeOK ==
    /\ st \in States
    /\ held \in 0..1 /\ accepted \in 0..2 /\ delivered \in 0..1
    /\ queued \in 0..1 /\ returned \in 0..1 /\ refused \in 0..MaxRefused

Init ==
    /\ st = "idle" /\ held = 0 /\ accepted = 0 /\ delivered = 0
    /\ queued = 0 /\ returned = 0 /\ refused = 0

(* wait(timeoutMs): park; a latched value is delivered at once. *)
Wait ==
    \/ /\ st = "idle"
       /\ st' = "waiting"
       /\ UNCHANGED <<held, accepted, delivered, queued, returned, refused>>
    \/ /\ st = "latched"
       /\ st' = "delivered" /\ held' = 0 /\ delivered' = delivered + 1
       /\ UNCHANGED <<accepted, queued, returned, refused>>

(* The deadline timer fires while the wait is still parked: { woken: false }.
   Once a wake made it pending, the timer's firing changes nothing (the wake
   won the race); that is the stutter TLC already explores. *)
Timeout ==
    /\ st = "waiting"
    /\ st' = "idle"
    /\ UNCHANGED <<held, accepted, delivered, queued, returned, refused>>

(* wake(value): accepted only once, and only while the waiter can still
   receive; otherwise it returns false and the caller keeps the value. *)
Wake ==
    \/ /\ accepted = 0 /\ st \in {"idle", "waiting"}
       /\ st' = IF st = "idle" THEN "latched" ELSE "pending"
       /\ held' = 1 /\ accepted' = accepted + 1
       /\ UNCHANGED <<delivered, queued, returned, refused>>
    \/ /\ (accepted = 1 \/ st = "dead") /\ refused < MaxRefused
       /\ refused' = refused + 1
       /\ UNCHANGED <<st, held, accepted, delivered, queued, returned>>

(* The wake's 0 ms timer runs the parked continuation with the value. *)
Resume ==
    /\ st = "pending"
    /\ st' = "delivered" /\ held' = 0 /\ delivered' = delivered + 1
    /\ UNCHANGED <<accepted, queued, returned, refused>>

(* The waiter dies before it got its value: its request hung up, its run
   failed, it was closed, or it was collected while latched. Cancellation is
   committed here; a value it held moves to the onUndelivered notification. *)
Cancel ==
    /\ st \in {"idle", "waiting", "latched", "pending"}
    /\ st' = "dead"
    /\ held' = 0
    /\ queued' = queued + held
    /\ UNCHANGED <<accepted, delivered, returned, refused>>

(* The deferred onUndelivered entry runs. *)
NotifyUndelivered ==
    /\ queued = 1
    /\ queued' = 0 /\ returned' = returned + 1
    /\ UNCHANGED <<st, held, accepted, delivered, refused>>

Next == Wait \/ Timeout \/ Wake \/ Resume \/ Cancel \/ NotifyUndelivered

(* The runtime's own steps are fair; the app's (Wait, Wake) and the world's
   (Timeout, Cancel) are not. *)
Spec == Init /\ [][Next]_vars /\ WF_vars(Resume) /\ WF_vars(NotifyUndelivered)

Conservation == accepted = delivered + returned + queued + held
SingleResolution == accepted <= 1
AtMostOnce   == delivered + returned <= 1
NoDeliverToDead == st = "dead" => delivered = 0
HeldMatchesState == (held = 1) <=> (st \in {"latched", "pending"})

(* An accepted value is not lost: it reaches the code or onUndelivered. A
   latched value stays held until a Wait or a Cancel takes it, so only a
   pending one is promised to resolve on its own. *)
EventuallyResolved == (st = "pending") ~> (delivered = 1 \/ returned = 1)
QueuedNotified     == (queued = 1) ~> (returned = 1)
=============================================================================
