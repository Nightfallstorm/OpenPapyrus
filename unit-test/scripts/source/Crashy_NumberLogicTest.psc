Scriptname Crashy_NumberLogicTest

Function RunSuite(OpenPapyrusTestSuite akSuite) Global
	akSuite.RunTest("Crashy_NumberLogic", "TEST_DivideByZero", TEST_DivideByZero())
	akSuite.RunTest("Crashy_NumberLogic", "TEST_MinIntDivideByNegativeOne", TEST_MinIntDivideByNegativeOne())
EndFunction

Bool Function TEST_DivideByZero() Global
	Int numerator = 1
	Int divisor = 0
	Int result = numerator / divisor
	Return True
EndFunction

Bool Function TEST_MinIntDivideByNegativeOne() Global
	Int minInt = -2147483647 - 1
	Int divisor = -1
	Int result = minInt / divisor
	Return True
EndFunction
