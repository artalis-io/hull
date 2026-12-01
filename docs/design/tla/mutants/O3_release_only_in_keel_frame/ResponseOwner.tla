--------------------------- MODULE ResponseOwner ---------------------------
(* Who owns a request's connection (docs/design/gateway_server_gaps.md D1a).
   One connection serves the requests 1..N in turn (keep-alive). Each has an
   owner state, changed only by the actions below:

     FREE       a Keel frame of this request is on the stack; nothing suspended
     OP         one Hull op of the run has the connection suspended
     HOLDER     the request's single holder op has it (an open stream, or a
                run waiting on detached ops: the same op)
     RELEASING  the response is final; the holder's deadline is due, and the
                event loop completes it (no timer to register: cannot fail)
     DONE       the connection was given back to Keel
     GONE       Keel cancelled the suspended op: the client hung up

   `linked` is Keel's own view: the op that suspends the connection, or
   <<"read", r>> while a body read is parked (the connection reads on; nothing
   is suspended). A run may end and leave that read behind: nothing owes the
   request an answer then but the frame that ends it. A frame
   is <<kind, r>>: "handler", "op" (inside Keel's completion of the holding
   op) or "det" (a detached op's resume: not a Keel frame). *)
EXTENDS Naturals

CONSTANTS N,        \* requests on the connection
          MaxDet,   \* detached ops in flight, per request
          MaxOps    \* ops a run may start, in all

VARIABLES cur, started, owner, linked, frame, run, stream, committed, det, ops,
          due, answers, fin, undriven, bad,
          refused,     \* some call was refused (reachability only)
          settles,     \* how often the run's end was processed
          inCompletion   \* Keel may still be inside the completion Release made
vars == <<cur, started, owner, linked, frame, run, stream, committed, det, ops,
          due, answers, fin, undriven, bad, refused, settles, inCompletion>>

Reqs  == 1..N
None  == <<"none", 0>>
InFrame(r) == frame[2] = r /\ frame # None
KeelFrame(r) == InFrame(r) /\ frame[1] \in {"handler", "op"}

Init ==
    /\ cur = 1
    /\ started = [r \in Reqs |-> FALSE]
    /\ owner = [r \in Reqs |-> "DONE"]
    /\ linked = None
    /\ frame = None
    /\ run = [r \in Reqs |-> "idle"]        \* idle running waiting ended
    /\ stream = [r \in Reqs |-> "none"]     \* none open ended cut
    /\ committed = [r \in Reqs |-> FALSE]   \* an early close()
    /\ det = [r \in Reqs |-> 0]
    /\ ops = [r \in Reqs |-> 0]
    /\ due = [r \in Reqs |-> FALSE]
    /\ answers = [r \in Reqs |-> 0]
    /\ fin = [r \in Reqs |-> FALSE]         \* the run's end was processed
    /\ undriven = [r \in Reqs |-> FALSE]    \* awaits a promise Hull does not drive
    /\ bad = "ok"
    /\ inCompletion = FALSE
    /\ refused = FALSE
    /\ settles = [r \in Reqs |-> 0]

Set(f, r, v) == [f EXCEPT ![r] = v]

(* Give the connection back to Keel as @r's answer. Legal only for the
   connection's current request, with nothing suspended on it. *)
Answer(r, stillLinked) ==
    /\ answers' = [answers EXCEPT ![r] = @ + 1]
    /\ bad' = IF bad # "ok" THEN bad
              ELSE IF cur # r THEN "wrong request answered"
              ELSE IF stillLinked THEN "sent while an op is suspended"
              ELSE "ok"

(* ── Keel ─────────────────────────────────────────────────────────── *)

Start(r) ==
    /\ linked = None /\ cur = r /\ ~started[r]
    (* From the event loop, or - pipelined - from inside the completion that
       gave the connection back. No other code of Hull may be running then:
       a frame still on the stack was entered by this dispatch. *)
    /\ \/ frame = None /\ bad' = bad
       \/ frame # None /\ r > 1 /\ frame[2] = r - 1 /\ inCompletion
          /\ bad' = IF bad = "ok" THEN "dispatched inside a frame" ELSE bad
    /\ started' = Set(started, r, TRUE)
    /\ owner' = Set(owner, r, "FREE")
    /\ frame' = <<"handler", r>>
    /\ run' = Set(run, r, "running")
    /\ UNCHANGED <<cur, linked, stream, committed, det, ops, due, answers, fin, undriven, inCompletion>>
    /\ UNCHANGED <<refused, settles>>

NextRequest ==
    /\ cur < N /\ started[cur] /\ owner[cur] = "DONE" /\ linked = None
    /\ cur' = cur + 1
    /\ UNCHANGED <<started, owner, linked, frame, run, stream, committed, det, ops, due, answers, fin, undriven, bad, inCompletion>>
    /\ UNCHANGED <<refused, settles>>

Hangup(r) ==   \* from the loop, or from inside a frame (Keel cancels on a failed write)
    /\ linked # None /\ linked[2] = r
    /\ owner[r] \in {"OP", "HOLDER", "RELEASING"}
    /\ linked' = None
    /\ owner' = Set(owner, r, "GONE")
    /\ due' = Set(due, r, FALSE)
    /\ IF committed[r] THEN UNCHANGED <<run, det, stream, fin, settles>>   \* not an abort
       ELSE /\ det' = Set(det, r, 0)
            /\ stream' = IF stream[r] = "open" THEN Set(stream, r, "cut") ELSE stream
            /\ IF InFrame(r) \/ fin[r]
               THEN UNCHANGED <<run, fin, settles>>       \* its frame's end settles it
               ELSE /\ run' = Set(run, r, "ended") /\ fin' = Set(fin, r, TRUE)
                    /\ settles' = [settles EXCEPT ![r] = @ + 1]
    /\ UNCHANGED <<cur, started, frame, committed, ops, answers, undriven, bad>> /\ inCompletion' = FALSE
    /\ UNCHANGED <<refused>>

(* The holder's deadline: outside any frame. Completing the holder drives the
   send, and a pipelined next request may be read and dispatched before the
   call returns: run inside a frame, that enters the VM under running code. *)
Release(r) ==
    /\ due[r] /\ frame = None
    /\ due' = Set(due, r, FALSE)
    /\ linked' = None
    /\ owner' = Set(owner, r, "DONE")
    /\ Answer(r, FALSE)
    /\ inCompletion' = (frame # None)
    /\ UNCHANGED <<cur, started, frame, run, stream, committed, det, ops, fin, undriven>>
    /\ UNCHANGED <<refused, settles>>

(* ── The run, inside a frame ──────────────────────────────────────── *)

StartOp(r) ==
    /\ InFrame(r) /\ run[r] = "running" /\ ops[r] < MaxOps
    /\ ops' = [ops EXCEPT ![r] = @ + 1]
    /\ IF owner[r] = "FREE"
       THEN /\ owner' = Set(owner, r, "OP") /\ linked' = <<"op", r>> /\ UNCHANGED det
       ELSE /\ det[r] < MaxDet
            /\ det' = [det EXCEPT ![r] = @ + 1] /\ UNCHANGED <<owner, linked>>
    /\ UNCHANGED <<cur, started, frame, run, stream, committed, due, answers, fin, undriven, bad>> /\ inCompletion' = FALSE
    /\ UNCHANGED <<refused, settles>>

(* req.multipart(): a read that needs more body. It takes the connection. *)
ParkRead(r) ==
    /\ InFrame(r) /\ run[r] = "running" /\ owner[r] = "FREE" /\ KeelFrame(r)
    /\ det[r] = 0 /\ ops[r] < MaxOps
    /\ ops' = [ops EXCEPT ![r] = @ + 1]
    /\ owner' = Set(owner, r, "OP") /\ linked' = <<"read", r>>
    /\ UNCHANGED <<cur, started, frame, run, stream, committed, det, due, answers, fin, undriven, bad, refused, settles>> /\ inCompletion' = FALSE

(* res.stream(): FREE arms the holder, HOLDER adopts it; in OP it is refused. *)
Open(r) ==
    /\ InFrame(r) /\ run[r] = "running" /\ stream[r] = "none"
    /\ owner[r] \in {"FREE", "HOLDER"}
    /\ stream' = Set(stream, r, "open")
    /\ owner' = Set(owner, r, "HOLDER")
    /\ linked' = <<"holder", r>>
    /\ UNCHANGED <<cur, started, frame, run, committed, det, ops, due, answers, fin, undriven, bad>> /\ inCompletion' = FALSE
    /\ UNCHANGED <<refused, settles>>

(* Arming failed, or refused (busy in OP, multipart, ...): nothing changes. *)
OpenRefused(r) ==
    /\ InFrame(r) /\ run[r] = "running" /\ stream[r] = "none"
    /\ refused' = TRUE
    /\ UNCHANGED <<cur, started, owner, linked, frame, run, stream, committed, det, ops, due, answers, fin, undriven, bad, settles>> /\ inCompletion' = FALSE

(* The holder was armed and the head then failed: part of it may be out. *)
OpenHeadFails(r) ==
    /\ InFrame(r) /\ run[r] = "running" /\ stream[r] = "none"
    /\ owner[r] \in {"FREE", "HOLDER"}
    /\ stream' = Set(stream, r, "cut")
    /\ committed' = Set(committed, r, TRUE)
    /\ owner' = Set(owner, r, "RELEASING") /\ linked' = <<"holder", r>> /\ due' = Set(due, r, TRUE)
    /\ UNCHANGED <<cur, started, frame, run, det, ops, answers, fin, undriven, bad, settles>> /\ inCompletion' = FALSE
    /\ UNCHANGED <<refused>>

(* An op that could not be started: the call raises, nothing changes. *)
OpRefused(r) ==
    /\ InFrame(r) /\ run[r] = "running" /\ refused' = TRUE
    /\ UNCHANGED <<cur, started, owner, linked, frame, run, stream, committed, det, ops, due, answers, fin, undriven, bad, settles>> /\ inCompletion' = FALSE

Close(r) ==
    /\ InFrame(r) /\ run[r] = "running" /\ stream[r] = "open"
    /\ stream' = Set(stream, r, "ended")
    /\ committed' = Set(committed, r, TRUE)
    /\ IF owner[r] = "HOLDER"
       THEN owner' = Set(owner, r, "RELEASING") /\ due' = Set(due, r, TRUE)
       ELSE UNCHANGED <<owner, due>>
    /\ UNCHANGED <<cur, started, linked, frame, run, det, ops, answers, fin, undriven, bad>> /\ inCompletion' = FALSE
    /\ UNCHANGED <<refused, settles>>

Await(r) ==
    /\ InFrame(r) /\ run[r] = "running"
    /\ (owner[r] = "OP" \/ det[r] > 0)
    /\ run' = Set(run, r, "waiting")
    /\ UNCHANGED <<cur, started, owner, linked, frame, stream, committed, det, ops, due, answers, fin, undriven, bad>> /\ inCompletion' = FALSE
    /\ UNCHANGED <<refused, settles>>

AwaitUndriven(r) ==
    /\ InFrame(r) /\ run[r] = "running"
    /\ run' = Set(run, r, "waiting")
    /\ undriven' = Set(undriven, r, TRUE)
    /\ UNCHANGED <<cur, started, owner, linked, frame, stream, committed, det, ops, due, answers, fin, bad>> /\ inCompletion' = FALSE
    /\ UNCHANGED <<refused, settles>>

EndRun(r) ==
    /\ InFrame(r) /\ run[r] = "running"
    /\ run' = Set(run, r, "ended")
    /\ UNCHANGED <<cur, started, owner, linked, frame, stream, committed, det, ops, due, answers, fin, undriven, bad>> /\ inCompletion' = FALSE
    /\ UNCHANGED <<refused, settles>>

(* ── The one frame-end rule, for every frame kind ─────────────────── *)

(* The run is over, or waits on nothing Hull drives. *)
Over(r) == run[r] = "ended" \/ (owner[r] = "GONE" /\ ~committed[r]) \/ (run[r] = "waiting" /\ undriven[r] /\ det[r] = 0 /\ owner[r] # "OP")

Settle(r) ==   \* the run's end: processed once, the stream with it
    IF fin[r] THEN UNCHANGED <<fin, run, stream, settles>>    \* a late resume of it
    ELSE /\ fin' = Set(fin, r, TRUE)
         /\ settles' = [settles EXCEPT ![r] = @ + 1]
         /\ run' = Set(run, r, "ended")
         /\ stream' = IF stream[r] = "open"
                      THEN Set(stream, r, IF run[r] = "ended" /\ owner[r] # "GONE"
                                          THEN "ended" ELSE "cut") ELSE stream

(* Nothing can keep the connection (allocation): the run is failed, its other
   ops no longer continue it, and the request is answered 500 by this frame. *)
HoldFails(r) ==
    /\ owner' = Set(owner, r, "DONE") /\ Settle(r)
    /\ Answer(r, linked # None) /\ UNCHANGED <<linked, due>>

FrameEnd(r) ==
    /\ InFrame(r) /\ run[r] # "running"
    /\ frame' = None
    /\ IF Over(r)
       THEN CASE owner[r] = "FREE" ->          \* this frame's own send
                   /\ owner' = Set(owner, r, "DONE") /\ Settle(r)
                   /\ Answer(r, linked # None) /\ UNCHANGED <<linked, due>>
              [] owner[r] = "HOLDER" /\ frame[1] = "det" ->
                   Settle(r) /\ UNCHANGED <<owner, linked, due, answers, bad>>
              [] owner[r] = "HOLDER" ->        \* never sends here: the loop does
                   /\ owner' = Set(owner, r, "RELEASING") /\ due' = Set(due, r, TRUE)
                   /\ Settle(r) /\ UNCHANGED <<linked, answers, bad>>
              [] owner[r] = "OP" /\ linked = <<"read", r>> ->   \* a read left behind
                   /\ owner' = Set(owner, r, "DONE") /\ linked' = None /\ Settle(r)
                   /\ Answer(r, FALSE) /\ UNCHANGED due
              [] owner[r] = "OP" ->            \* its resume ends the request
                   UNCHANGED <<owner, linked, due, answers, bad, fin, run, stream, settles>>
              [] OTHER ->                      \* RELEASING, DONE, GONE: the run alone
                   Settle(r) /\ UNCHANGED <<owner, linked, due, answers, bad>>
       ELSE IF owner[r] = "FREE"
       THEN \/ /\ owner' = Set(owner, r, "HOLDER") /\ linked' = <<"holder", r>>
               /\ UNCHANGED <<due, answers, bad, fin, run, stream, settles>>
            \/ HoldFails(r)
       ELSE UNCHANGED <<owner, linked, due, answers, bad, fin, run, stream, settles>>
    /\ UNCHANGED <<cur, started, committed, det, ops, undriven>> /\ inCompletion' = FALSE
    /\ UNCHANGED <<refused>>

(* ── Resumes ──────────────────────────────────────────────────────── *)

(* A resume may or may not continue the run's code (Promise.all, an
   un-awaited op); the last op of a driven wait does. *)
Continue(r, last) ==
    \/ /\ run[r] = "waiting" /\ ~undriven[r] /\ run' = Set(run, r, "running")
    \/ /\ (run[r] # "waiting" \/ undriven[r] \/ ~last) /\ UNCHANGED run

OpResume(r) ==
    /\ frame = None /\ linked \in {<<"op", r>>, <<"read", r>>}
    /\ linked' = None
    /\ owner' = Set(owner, r, "FREE")
    /\ frame' = <<"op", r>>
    /\ Continue(r, det[r] = 0)
    /\ UNCHANGED <<cur, started, stream, committed, det, ops, due, answers, fin, undriven, bad>> /\ inCompletion' = FALSE
    /\ UNCHANGED <<refused, settles>>

DetResume(r) ==
    /\ frame = None /\ det[r] > 0
    /\ det' = [det EXCEPT ![r] = @ - 1]
    /\ frame' = <<"det", r>>
    /\ Continue(r, det[r] = 1 /\ owner[r] # "OP")
    /\ UNCHANGED <<cur, started, owner, linked, stream, committed, ops, due, answers, fin, undriven, bad>> /\ inCompletion' = FALSE
    /\ UNCHANGED <<refused, settles>>

Next ==
    \/ NextRequest
    \/ \E r \in Reqs :
         \/ Start(r) \/ Hangup(r) \/ Release(r) \/ StartOp(r) \/ ParkRead(r) \/ Open(r) \/ OpenRefused(r)
         \/ OpenHeadFails(r) \/ OpRefused(r) \/ Close(r)
         \/ Await(r) \/ AwaitUndriven(r) \/ EndRun(r) \/ FrameEnd(r)
         \/ OpResume(r) \/ DetResume(r)

(* Fair: what Hull and Keel do by themselves. The client (Hangup) and the
   next request are not. A run in a frame leaves it (budget and deadline). *)
Fairness == \A r \in Reqs :
    /\ WF_vars(FrameEnd(r)) /\ WF_vars(Release(r)) /\ WF_vars(linked = <<"op", r>> /\ OpResume(r))
    /\ WF_vars(DetResume(r)) /\ WF_vars(EndRun(r) \/ Await(r) \/ AwaitUndriven(r))
Spec == Init /\ [][Next]_vars /\ Fairness

(* ── What must hold ───────────────────────────────────────────────── *)

TypeOK ==
    /\ owner \in [Reqs -> {"FREE", "OP", "HOLDER", "RELEASING", "DONE", "GONE"}]
    /\ det \in [Reqs -> 0..MaxDet] /\ answers \in [Reqs -> 0..(MaxOps + 3)]
NothingBad     == bad = "ok"
SettledOnce    == \A r \in Reqs : settles[r] <= 1
AnsweredOnce   == \A r \in Reqs : answers[r] <= 1
OwnerIsKeels   == \A r \in Reqs :
    /\ (owner[r] = "OP") <=> (linked \in {<<"op", r>>, <<"read", r>>})
    /\ (owner[r] \in {"HOLDER", "RELEASING"}) <=> (linked = <<"holder", r>>)
FreeOnlyInFrame == \A r \in Reqs : owner[r] = "FREE" => KeelFrame(r)
DueIsReleasing == \A r \in Reqs : due[r] <=> owner[r] = "RELEASING"
StreamHolds    == \A r \in Reqs : stream[r] = "open" => owner[r] = "HOLDER"
CommitReleases == \A r \in Reqs : committed[r] => owner[r] \in {"RELEASING", "DONE", "GONE"}
EndProcessed   == \A r \in Reqs : (run[r] = "ended" /\ ~InFrame(r)) => (fin[r] \/ owner[r] = "OP")
NoHeldEnd      == \A r \in Reqs : (fin[r] /\ ~InFrame(r)) => owner[r] # "HOLDER"
NoUndrivenHold == \A r \in Reqs :
    (run[r] = "waiting" /\ undriven[r] /\ det[r] = 0 /\ ~InFrame(r)) => owner[r] # "HOLDER"

(* Answered, and not by an early close(): the run was settled with it. *)
AnsweredSettled == \A r \in Reqs : (answers[r] > 0 /\ ~committed[r]) => fin[r]

(* A run that ended does not wait for a body nobody reads. *)
NoReadHoldsEnd == \A r \in Reqs :
    (run[r] = "ended" /\ ~InFrame(r)) => linked # <<"read", r>>

(* A hang-up after the response was committed never ends the run. *)
CommittedSurvives == [][\A r \in Reqs :
    (committed[r] /\ owner[r] # "GONE" /\ owner'[r] = "GONE") => run'[r] = run[r]]_vars
(* A response given back, or whose client is gone, never regains authority. *)
NoRegain == [][\A r \in Reqs :
    (started[r] /\ owner[r] \in {"DONE", "GONE"}) => owner'[r] = owner[r]]_vars
(* A refused call changes nothing of the connection or the response. *)
RefusalChangesNothing == [][refused' # refused =>
    UNCHANGED <<owner, linked, due, stream, committed, answers, det, run>>]_vars
(* Every started request is answered or its client is gone, and its run ends. *)
Resolved == \A r \in Reqs : started[r] ~>
    (answers[r] = 1 \/ owner[r] = "GONE" \/ linked = <<"read", r>>)   \* awaiting the client's body
RunEnds  == \A r \in Reqs : started[r] ~> (fin[r] \/ linked = <<"read", r>>)
=============================================================================
