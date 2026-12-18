Scriptname Vanilla_NumberLogicTest

Function RunSuite(OpenPapyrusTestSuite akSuite) Global
	akSuite.RunTest("Vanilla_NumberLogic", "TEST_IntOverflow", TEST_IntOverflow())
EndFunction

Bool Function TEST_IntOverflow() Global
	Int maxInt = 2147483647
	Int minInt = -2147483647 - 1
	Int result = maxInt + 1
	Return result == minInt
EndFunction
