----------------------------- MODULE EntryExit -----------------------------
(* Where a finished response is handed to Keel (docs/design/
   gateway_server_gaps.md D1a "Release"). ResponseOwner.tla says who has the
   connection; this says when a RELEASING holder is completed, against a loop
   whose other entries may block or never return.

   An entry is one call of Hull from the loop: a handler, a resume, a timer. It
   runs on the VM (possibly on the VM thread), then the op's own cleanup runs,
   then the loop thread has the baton back and the outermost entry EXITS. Only
   there are due holders completed. The holder's deadline, swept once per tick,
   is the fallback. Both go through one transition, RELEASING -> DONE.

   Completing a holder may dispatch that connection's next request before it
   returns: a nested entry, one level down. *)
EXTENDS Naturals, Sequences

CONSTANTS R,        \* requests, each on its own connection
          Bound,    \* holders one exit completes at most
          MaxEnt    \* entries in all

VARIABLES owner,    \* [R -> "HOLDER" | "RELEASING" | "DONE" | "GONE"]
          due,      \* requests whose holder is on the due list (a sequence)
          stack,    \* entries on the loop's stack: <<[phase, kind, n]>>
          draining, \* an exit is completing holders
          left,     \* how many it may still complete
          tick,     \* "dispatch" | "sweep": where the loop is
          answers, n, freed, stuck, bad, dead,
          spent     \* holders completed by the exit in progress
vars == <<owner, due, stack, draining, left, tick, answers, n, freed, stuck, bad, dead, spent>>

Phases == {"vm", "cleanup", "exit"}
Top    == stack[Len(stack)]
Depth  == Len(stack)
SetTop(p) == [stack EXCEPT ![Len(stack)].phase = p]
Has(s, x) == \E i \in 1..Len(s) : s[i] = x
Without(s, x) == SelectSeq(s, LAMBDA y : y # x)
VmBusy == \E i \in 1..Depth : stack[i].phase \in {"vm", "cleanup"}

Init ==
    /\ owner = [r \in R |-> "HOLDER"] /\ due = <<>> /\ stack = <<>>
    /\ draining = FALSE /\ left = 0 /\ tick = "dispatch"
    /\ answers = [r \in R |-> 0] /\ n = 0 /\ freed = {} /\ stuck = FALSE
    /\ bad = "ok" /\ dead = FALSE /\ spent = 0

Alive == ~dead /\ ~stuck

(* The one release transition, for both paths. *)
Complete(r) ==
    /\ owner' = [owner EXCEPT ![r] = IF draining THEN "DONE" ELSE @]
    /\ due' = Without(due, r)
    /\ answers' = [answers EXCEPT ![r] = @ + 1]
    /\ bad' = IF bad # "ok" THEN bad
              ELSE IF VmBusy THEN "completed with the VM or an op's cleanup on the stack"
              ELSE IF r \in freed THEN "a freed holder completed"
              ELSE "ok"

(* The loop calls Hull. Nested only from inside a completion (draining). *)
Enter(nested) ==
    /\ Alive /\ n < MaxEnt
    /\ IF nested THEN draining /\ Depth = 1 /\ Top.phase = "exit"
       ELSE Depth = 0 /\ tick = "dispatch"
    /\ n' = n + 1
    /\ stack' = Append(stack, [phase |-> "vm"])
    /\ UNCHANGED <<owner, due, draining, left, tick, answers, freed, stuck, bad, dead, spent>>

(* The running code ends a run, or closes a stream: its own or (a shared
   stream object) another request's. *)
MakeDue(r) ==
    /\ Alive /\ Depth > 0 /\ Top.phase = "vm" /\ owner[r] = "HOLDER"
    /\ owner' = [owner EXCEPT ![r] = "RELEASING"]
    /\ due' = Append(due, r)
    /\ UNCHANGED <<stack, draining, left, tick, answers, n, freed, stuck, bad, dead, spent>>

(* A native call that never returns: the process ends at the ceiling. *)
GetStuck ==
    /\ Alive /\ Depth > 0 /\ Top.phase = "vm"
    /\ stuck' = TRUE
    /\ UNCHANGED <<owner, due, stack, draining, left, tick, answers, n, freed, bad, dead, spent>>
Die == /\ stuck /\ ~dead /\ dead' = TRUE
       /\ UNCHANGED <<owner, due, stack, draining, left, tick, answers, n, freed, stuck, bad, spent>>

VmReturns ==
    /\ Alive /\ Depth > 0 /\ Top.phase = "vm"
    /\ stack' = SetTop("cleanup")
    /\ UNCHANGED <<owner, due, draining, left, tick, answers, n, freed, stuck, bad, dead, spent>>

(* The op's cleanup is over and the baton is back on the loop thread. The
   outermost entry starts to exit; a nested one leaves its holders to it. *)
CleanupDone ==
    /\ Alive /\ Depth > 0 /\ Top.phase = "cleanup"
    /\ IF Depth = 1
       THEN stack' = SetTop("exit") /\ draining' = TRUE /\ left' = Bound /\ spent' = 0
       ELSE stack' = SubSeq(stack, 1, Depth - 1) /\ UNCHANGED <<draining, left>> /\ UNCHANGED spent
    /\ UNCHANGED <<owner, due, tick, answers, n, freed, stuck, bad, dead>>

ExitStep ==
    /\ Alive /\ Depth = 1 /\ Top.phase = "exit" /\ draining /\ due # <<>> /\ left > 0
    /\ Complete(Head(due))
    /\ left' = left - 1 /\ spent' = spent + 1
    /\ UNCHANGED <<stack, draining, tick, n, freed, stuck, dead>>

ExitDone ==
    /\ Alive /\ Depth = 1 /\ Top.phase = "exit" /\ draining /\ (due = <<>> \/ left = 0)
    /\ stack' = <<>> /\ draining' = FALSE
    /\ UNCHANGED <<owner, due, left, tick, answers, n, freed, stuck, bad, dead, spent>>

(* The loop, between entries. *)
ToSweep == /\ Alive /\ Depth = 0 /\ tick = "dispatch" /\ due # <<>> /\ tick' = "sweep"
           /\ UNCHANGED <<owner, due, stack, draining, left, answers, n, freed, stuck, bad, dead, spent>>
SweepOne == /\ Alive /\ Depth = 0 /\ tick = "sweep" /\ due # <<>>
            /\ Complete(Head(due))
            /\ UNCHANGED <<stack, draining, left, tick, n, freed, stuck, dead, spent>>
SweepDone == /\ Alive /\ Depth = 0 /\ tick = "sweep" /\ due = <<>> /\ tick' = "dispatch"
             /\ UNCHANGED <<owner, due, stack, draining, left, answers, n, freed, stuck, bad, dead, spent>>

(* Keel cancels the holder: a hang-up, or a failed send inside a frame. *)
Hangup(r) ==
    /\ Alive /\ owner[r] \in {"HOLDER", "RELEASING"}
    /\ owner' = [owner EXCEPT ![r] = "GONE"]
    /\ due' = Without(due, r) /\ freed' = freed \cup {r}
    /\ UNCHANGED <<stack, draining, left, tick, answers, n, stuck, bad, dead, spent>>

(* Teardown, between entries: every holder still suspended is cancelled -
   after the due ones were completed. *)
Teardown ==
    /\ Alive /\ Depth = 0 /\ dead' = TRUE
    /\ due = <<>>
    /\ owner' = [r \in R |-> IF owner[r] = "HOLDER" THEN "GONE" ELSE owner[r]]
    /\ UNCHANGED <<due, stack, draining, left, tick, answers, n, freed, stuck, bad, spent>>
FlushOne == /\ Alive /\ Depth = 0 /\ due # <<>>       \* teardown's first step
            /\ Complete(Head(due))
            /\ UNCHANGED <<stack, draining, left, tick, n, freed, stuck, dead, spent>>

Next ==
    \/ Enter(FALSE) \/ Enter(TRUE) \/ GetStuck \/ Die \/ VmReturns \/ CleanupDone
    \/ ExitStep \/ ExitDone \/ ToSweep \/ SweepOne \/ SweepDone \/ Teardown \/ FlushOne
    \/ \E r \in R : MakeDue(r) \/ Hangup(r)

Fairness == WF_vars(VmReturns) /\ WF_vars(CleanupDone) /\ WF_vars(ExitStep)
            /\ WF_vars(ExitDone) /\ WF_vars(ToSweep) /\ WF_vars(SweepOne) /\ WF_vars(SweepDone)
            /\ WF_vars(Die)
Spec == Init /\ [][Next]_vars /\ Fairness

TypeOK == /\ owner \in [R -> {"HOLDER", "RELEASING", "DONE", "GONE"}]
          /\ Depth <= 2 /\ \A i \in 1..Depth : stack[i].phase \in Phases
NothingBad    == bad = "ok"
AnsweredOnce  == \A r \in R : answers[r] <= 1
DueIsReleasing == \A r \in R : Has(due, r) <=> owner[r] = "RELEASING"
DueOnce       == \A r \in R : Len(SelectSeq(due, LAMBDA y : y = r)) <= 1
NoStaleDue    == \A r \in freed : ~Has(due, r)
(* The defect found natively: another entry starts while a finished response
   is still waiting. Only what one exit's bound left over may wait, and only
   until the next sweep. *)
NoneWaits     == (Depth = 0 /\ ~dead) => Len(due) = 0 \/ left = 0
(* One exit completes at most Bound, whatever nested entries add. *)
Bounded == spent <= Bound
(* A nested entry runs only inside a completion made by an exit. *)
NestedInExit == Depth = 2 => (draining /\ stack[1].phase = "exit")
(* An orderly stop loses nothing that was finished. *)
NoTeardownLoss == (dead /\ ~stuck) => due = <<>>
(* A later entry never starts over a finished response (the same fact at the
   moment it matters): an outermost entry begins with nothing due, but for
   what an earlier exit's bound left. *)
EnterClean == [][(Depth = 0 /\ Len(stack') = 1) => (due = <<>> \/ left = 0)]_vars
(* A nested entry may find due holders of the exit it runs inside: they are
   completed when it returns. If it never returns they are lost with it. *)
Delivered == \A r \in R : owner[r] = "RELEASING" ~> (owner[r] \in {"DONE", "GONE"} \/ stuck)
=============================================================================
