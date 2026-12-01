----------------------------- MODULE EntryExit -----------------------------
(* Where a finished response is handed to Keel (docs/design/
   gateway_server_gaps.md D1a "Release"). ResponseOwner.tla says who has the
   connection; this says when a RELEASING holder is completed, against a loop
   whose other entries may block or never return.

   An entry is one call of Hull from the loop: a handler, a resume, a timer. It
   runs on the VM (possibly on the VM thread), then the op's own cleanup runs,
   then the loop thread has the baton back and the entry EXITS. The exit of the
   outermost entry completes the one holder in the slot. The holder's deadline,
   swept once per tick, completes what no exit did. Both go through Complete.

   An entry may nest in a completion (a dispatch of the connection's next
   request). Only the outermost one's exit completes anything; the model nests
   entries freely to check that. *)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS R,        \* requests, each on its own connection
          None,
          MaxEnt    \* entries in all

VARIABLES owner,    \* [R -> "HOLDER" | "RELEASING" | "DONE" | "GONE"]
          slot,     \* the holder the next exit completes, or None
          stack,    \* entries on the loop's stack, outermost first
          tick,     \* "dispatch" | "sweep"
          answers, n, gone, stuck, bad, dead, stopped
vars == <<owner, slot, stack, tick, answers, n, gone, stuck, bad, dead, stopped>>

Depth  == Len(stack)
Top    == stack[Depth]
Due    == {r \in R : owner[r] = "RELEASING"}
CodeOnStack == \E i \in 1..Depth : stack[i].phase \in {"vm", "cleanup"}
Alive  == ~dead /\ ~stuck
Same(v) == UNCHANGED v

Init ==
    /\ owner = [r \in R |-> "HOLDER"] /\ slot = None /\ stack = <<>> /\ tick = "dispatch"
    /\ answers = [r \in R |-> 0] /\ n = 0 /\ gone = {} /\ stuck = FALSE
    /\ bad = "ok" /\ dead = FALSE /\ stopped = FALSE

Flag(m) == IF bad = "ok" THEN m ELSE bad

(* The one release transition, for both paths. *)
Complete(r) ==
    /\ owner' = [owner EXCEPT ![r] = "DONE"]
    /\ slot' = IF slot = r THEN None ELSE slot
    /\ answers' = [answers EXCEPT ![r] = @ + 1]
    /\ bad' = IF CodeOnStack THEN Flag("completed with code or cleanup on the stack")
              ELSE IF r \in gone THEN Flag("a freed holder completed")
              ELSE bad

Push == stack' = Append(stack, [phase |-> "vm"]) /\ n' = n + 1

(* The loop calls Hull - or, once it has stopped, the pool's teardown does: the
   done_fn of an op that had finished resumes its run. *)
Enter ==
    /\ Alive /\ n < MaxEnt /\ Depth = 0 /\ tick = "dispatch"
    /\ Push /\ Same(<<owner, slot, tick, answers, gone, stuck, bad, dead, stopped>>)
(* A completion dispatches the connection's next request. Not while stopping: the
   completion ends the connection's keep-alive first. *)
Redispatch ==
    /\ Alive /\ ~stopped /\ n < MaxEnt /\ Depth = 1 /\ Top.phase = "completing"
    /\ Push /\ Same(<<owner, slot, tick, answers, gone, stuck, bad, dead, stopped>>)
(* A nested entry. *)
NestedEntry ==
    /\ Alive /\ n < MaxEnt /\ Depth \in 1..2 /\ Top.phase = "vm"
    /\ Push /\ Same(<<owner, slot, tick, answers, gone, stuck, bad, dead, stopped>>)

(* A run ends: its holder becomes due, and takes the slot if it is free. *)
MakeDue(r) ==
    /\ Alive /\ Depth > 0 /\ Top.phase = "vm" /\ owner[r] = "HOLDER"
    /\ owner' = [owner EXCEPT ![r] = "RELEASING"]
    /\ slot' = IF slot = None THEN r ELSE slot
    /\ Same(<<stack, tick, answers, n, gone, stuck, bad, dead, stopped>>)

GetStuck ==   \* a native call that never returns: the ceiling ends the process
    /\ Alive /\ Depth > 0 /\ Top.phase = "vm" /\ stuck' = TRUE
    /\ Same(<<owner, slot, stack, tick, answers, n, gone, bad, dead, stopped>>)
Die == stuck /\ ~dead /\ dead' = TRUE
       /\ Same(<<owner, slot, stack, tick, answers, n, gone, stuck, bad, stopped>>)

VmReturns ==
    /\ Alive /\ Depth > 0 /\ Top.phase = "vm"
    /\ stack' = [stack EXCEPT ![Depth].phase = "cleanup"]
    /\ Same(<<owner, slot, tick, answers, n, gone, stuck, bad, dead, stopped>>)

(* The cleanup is over and the baton is back. The exit completes the slot's
   holder only when nothing is left below this entry. *)
Exit ==
    /\ Alive /\ Depth > 0 /\ Top.phase = "cleanup"
    /\ IF Depth = 1 /\ slot # None /\ Cardinality(Due) = 1
       THEN stack' = [stack EXCEPT ![1].phase = "exit"]
       ELSE stack' = SubSeq(stack, 1, Depth - 1)
    /\ Same(<<owner, slot, tick, answers, n, gone, stuck, bad, dead, stopped>>)
ExitComplete ==
    /\ Alive /\ Depth = 1 /\ Top.phase = "exit"
    /\ IF slot # None
       THEN Complete(slot) /\ stack' = [stack EXCEPT ![1].phase = "completing"]
       ELSE stack' = <<>> /\ Same(<<owner, slot, answers, bad>>)
    /\ Same(<<tick, n, gone, stuck, dead, stopped>>)
(* One completion per exit: a holder the nested dispatch left is its deadline's. *)
ExitDone ==
    /\ Alive /\ Depth = 1 /\ Top.phase = "completing" /\ stack' = <<>>
    /\ Same(<<owner, slot, tick, answers, n, gone, stuck, bad, dead, stopped>>)

ToSweep == Alive /\ ~stopped /\ Depth = 0 /\ tick = "dispatch" /\ Due # {} /\ tick' = "sweep"
           /\ Same(<<owner, slot, stack, answers, n, gone, stuck, bad, dead, stopped>>)
SweepOne == /\ Alive /\ ~stopped /\ Depth = 0 /\ tick = "sweep"
            /\ \E r \in Due : Complete(r)
            /\ stack' = <<[phase |-> "completing"]>>
            /\ Same(<<tick, n, gone, stuck, dead, stopped>>)
SweepDone == Alive /\ Depth = 0 /\ tick = "sweep" /\ Due = {} /\ tick' = "dispatch"
             /\ Same(<<owner, slot, stack, answers, n, gone, stuck, bad, dead, stopped>>)

Cancel(r) == /\ owner' = [owner EXCEPT ![r] = "GONE"] /\ gone' = gone \cup {r}
             /\ slot' = IF slot = r THEN None ELSE slot
Hangup(r) == /\ Alive /\ owner[r] \in {"HOLDER", "RELEASING"} /\ Cancel(r)
             /\ Same(<<stack, tick, answers, n, stuck, bad, dead, stopped>>)

(* The loop has stopped: no deadline is swept and no request dispatched. Resumes
   may still run, and their exits complete. Then what is suspended is cancelled. *)
Stop == Alive /\ ~stopped /\ Depth = 0 /\ stopped' = TRUE
        /\ Same(<<owner, slot, stack, tick, answers, n, gone, stuck, bad, dead>>)
Teardown(r) == /\ Alive /\ stopped /\ Depth = 0 /\ owner[r] \in {"HOLDER", "RELEASING"} /\ Cancel(r)
               /\ Same(<<stack, tick, answers, n, stuck, bad, dead, stopped>>)

Next == \/ Enter \/ Redispatch \/ NestedEntry \/ GetStuck \/ Die \/ VmReturns \/ Exit
        \/ ExitComplete \/ ExitDone \/ ToSweep \/ SweepOne \/ SweepDone \/ Stop
        \/ \E r \in R : MakeDue(r) \/ Hangup(r) \/ Teardown(r)
Fairness == WF_vars(VmReturns) /\ WF_vars(Exit) /\ WF_vars(ExitComplete) /\ WF_vars(ExitDone)
            /\ WF_vars(ToSweep) /\ WF_vars(SweepOne) /\ WF_vars(SweepDone) /\ WF_vars(Die)
            /\ \A r \in R : WF_vars(Teardown(r))
Spec == Init /\ [][Next]_vars /\ Fairness

TypeOK == /\ owner \in [R -> {"HOLDER", "RELEASING", "DONE", "GONE"}]
          /\ slot \in R \cup {None} /\ Depth <= 3
          /\ \A i \in 1..Depth : stack[i].phase \in {"vm", "cleanup", "exit", "completing"}
NothingBad   == bad = "ok"
AnsweredOnce == \A r \in R : answers[r] <= 1
SlotIsDue    == slot # None => owner[slot] = "RELEASING"
DoneIsAnswered == \A r \in R : (owner[r] = "DONE") <=> (answers[r] = 1)
(* A completion's nested dispatch is the only entry over a completion. *)
OneCompletion == Cardinality({i \in 1..Depth : stack[i].phase = "completing"}) <= 1
NoDispatchStopping == [][(stopped /\ Depth > 0 /\ Top.phase = "completing")
                         => Len(stack') <= Len(stack)]_vars
(* Together, the defect found natively cannot recur for a first holder: it takes
   the slot, and no outermost entry exits without completing the slot. A second
   one, or one whose slot-mate hung up, is its deadline's. *)
TakesSlot == [][\A r \in R : (owner[r] = "HOLDER" /\ owner'[r] = "RELEASING" /\ slot = None)
                             => slot' = r]_vars
ExitCompletes == [][(Depth = 1 /\ Len(stack') = 0 /\ Top.phase # "completing") => slot = None]_vars
Delivered == \A r \in R : owner[r] = "RELEASING" ~> (owner[r] \in {"DONE", "GONE"} \/ stuck)
=============================================================================
