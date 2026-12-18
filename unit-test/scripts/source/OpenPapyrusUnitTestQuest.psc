scriptname OpenPapyrusUnitTestQuest extends Quest

Spell Property OpenPapyrusUnitTestSpell Auto

Event OnInit()
    Game.GetPlayer().AddSpell(OpenPapyrusUnitTestSpell)
EndEvent
