Scriptname PD_CrewMusterMatScript extends ObjectReference

SQ_CrewScript Property SQ_Crew Auto Const

int kTimerArrival1 = 1 Const
int kTimerArrival2 = 2 Const

bool bBusy = false

Event OnCellAttach()
    ScheduleArrivalMuster()
EndEvent

Event OnLoad()
    ScheduleArrivalMuster()
EndEvent

Function ScheduleArrivalMuster()
    ; Coalesced timers: catch fast-travel spawns (2.5s) and any late-streaming crew (6.0s).
    StartTimer(2.5, kTimerArrival1)
    StartTimer(6.0, kTimerArrival2)
EndFunction

Event OnWorkshopObjectGrabbed(ObjectReference akReference)
    CancelTimer(kTimerArrival1)
    CancelTimer(kTimerArrival2)
EndEvent

Event OnWorkshopObjectRemoved(ObjectReference akReference)
    CancelTimer(kTimerArrival1)
    CancelTimer(kTimerArrival2)
EndEvent

Event OnTimer(int aiTimerID)
    if aiTimerID == kTimerArrival1 || aiTimerID == kTimerArrival2
        MusterSwimmingCrew(false)
    endif
EndEvent

Event OnActivate(ObjectReference akActionRef)
    if akActionRef == Game.GetPlayer()
        MusterSwimmingCrew(true)
    endif
EndEvent

Function MusterSwimmingCrew(bool abNotify)
    if bBusy
        return
    endif
    if !PD_SeaFieldNative.IsPluginActive()
        if abNotify
            Debug.Notification("SeaField plugin is not active.")
        endif
        return
    endif
    if !Self.Is3DLoaded()
        return
    endif

    bBusy = true

    if PD_SeaFieldNative.IsRefInWater(Self)
        if abNotify
            Debug.Notification("Crew Muster Mat must be placed inside a dry hab.")
            PD_SeaFieldNative.Log("manual muster skipped: mat is currently underwater")
        endif
        bBusy = false
        return
    endif

    ObjectReference workshop = Self.GetWorkshop()
    if !workshop
        if abNotify
            Debug.Notification("Crew Muster Mat is not linked to an outpost.")
        endif
        bBusy = false
        return
    endif

    Actor[] crew = CollectOutpostCrew(workshop)
    int moved = 0
    int total = crew.Length
    int i = 0
    while i < total
        Actor member = crew[i]
        if member && !member.IsDead() && !member.IsDisabled()
            if PD_SeaFieldNative.IsActorInWater(member)
                float dx = OffsetX(moved)
                float dy = OffsetY(moved)
                member.MoveTo(Self, dx, dy, 0.06, true, true)
                member.EvaluatePackage(true)
                moved += 1
            endif
        endif
        i += 1
    endwhile

    if moved > 0
        PD_SeaFieldNative.Log("mustered " + moved + " of " + total + " outpost crew indoors (manual=" + abNotify + ")")
    elseif abNotify
        PD_SeaFieldNative.Log("manual muster: 0 of " + total + " outpost crew in water")
    endif

    if abNotify
        if moved == 0
            Debug.Notification("No crew members in the water.")
        elseif moved == 1
            Debug.Notification("Mustered 1 crew member indoors.")
        else
            Debug.Notification("Mustered " + moved + " crew members indoors.")
        endif
    endif

    bBusy = false
EndFunction

Actor[] Function CollectOutpostCrew(ObjectReference akWorkshop)
    Actor[] result = new Actor[0]

    Actor[] direct = akWorkshop.GetAllCrewMembers()
    int i = 0
    while direct && i < direct.Length
        Actor a = direct[i]
        if a && result.Find(a) < 0
            result.Add(a)
        endif
        i += 1
    endwhile

    if SQ_Crew
        Actor[] assigned = SQ_Crew.GetCrewAssignedToOutpost(akWorkshop)
        i = 0
        while assigned && i < assigned.Length
            Actor b = assigned[i]
            if b && result.Find(b) < 0
                result.Add(b)
            endif
            i += 1
        endwhile
    endif

    return result
EndFunction

float Function OffsetX(int aiSlot)
    int s = aiSlot % 9
    if s == 0 || s == 7 || s == 8
        return 0.0
    elseif s == 1 || s == 4
        return 0.40
    elseif s == 2 || s == 3
        return -0.40
    elseif s == 5
        return 0.44
    endif
    return -0.44
EndFunction

float Function OffsetY(int aiSlot)
    int s = aiSlot % 9
    if s == 0 || s == 5 || s == 6
        return 0.0
    elseif s == 1 || s == 3
        return 0.40
    elseif s == 2 || s == 4
        return -0.40
    elseif s == 7
        return 0.44
    endif
    return -0.44
EndFunction
