Scriptname PD_SeaFieldNative Hidden Native

; Native bridge bound by SeaField.dll (src/papyrus_bridge.cpp).
bool Function IsPluginActive() global native
bool Function IsActorInWater(Actor akActor) global native
bool Function IsRefInWater(ObjectReference akRef) global native
Function Log(string asMessage) global native
