Scriptname OpenPapyrus_FunctionCallTest

Function RunSuite(OpenPapyrusTestSuite akSuite) Global
	akSuite.RunTest("OpenPapyrus_FunctionCall", "TEST_RecursionLimit", TEST_RecursionLimit())
EndFunction

; Passes if the VM aborts the recursion before reaching the target depth
Bool Function TEST_RecursionLimit() Global
	Int target = 3000
	Return Recurse(0, target) != target
EndFunction

Int Function Recurse(Int aiDepth, Int aiTarget) Global
	If aiDepth >= aiTarget
		Return aiDepth
	EndIf
	Return Recurse(aiDepth + 1, aiTarget)
EndFunction
