Scriptname OpenPapyrusTestSuite Extends ActiveMagicEffect

GlobalVariable Property OpenPapyrusTestRunning Auto

Message Property OpenPapyrusTestOptions Auto

Int TotalTests = 0
Int TotalTestsPassed = 0

String testLog = "OpenPapyrus_Test_Results"
; ---------------------------------- TEST SUITE -------------------------------------------

; Set of vanilla test scripts "Vanilla_XYZTest"
; Covers tests that pass in vanilla VM
Function RunVanillaTestSuite()
	Vanilla_NumberLogicTest.RunSuite(self)
EndFunction

; Set of Open Papyrus test scripts "OpenPapyrus_XYZTest"
; Covers tests that pass in OpenPapyrus, but wouldn't pass in vanilla
Function RunOpenPapyrusTestSuite()
	OpenPapyrus_FunctionCallTest.RunSuite(self)
EndFunction

; Set of Crashy test scripts "Crashy_XYZTest"
; Covers tests that can causes crashes on failure, vanilla or otherwise
; Must always run last so the other tests get to run first
Function RunCrashyTestSuite()
	Crashy_NumberLogicTest.RunSuite(self)
EndFunction

; -----------------------------------------------------------------------------------------


; ---------------------------------------- Test Reporting ---------------------------------

Function RunTest(string asTestSuiteName, string asTestName, bool abPassed)
	String padded = asTestSuiteName
	While StringUtil.GetLength(padded) < 30
		padded += " "
	EndWhile
	padded += " [" + asTestName + "]"
	While StringUtil.GetLength(padded) < 88
		padded += " "
	EndWhile

	totalTests = totalTests + 1
	if abPassed
		TotalTestsPassed = TotalTestsPassed + 1
		LogLine(padded + "PASSED")
	else
		LogLine(padded + "FAILED")
	endif

EndFunction

Function ReportResults()
	String results = "Results: " + TotalTestsPassed + " / " + TotalTests + " PASSED"
	LogLine(results)
	Debug.MessageBox(results)
EndFunction

; ----------------------------------------------------------------------------------------

; --------------------------------------- Test Setup -------------------------------------

Function SetupForTests()
	Debug.OpenUserLog(testLog)
	LogLine("---------------------------------- TEST START ------------------------------------------")
EndFunction

Function TeardownAfterTests()
	LogLine("---------------------------------- TEST END --------------------------------------------")
	Debug.CloseUserLog(testLog)
	TotalTests = 0
	TotalTestsPassed = 0
EndFunction

Function LogLine(string asText)
	Debug.TraceUser(testLog, asText)
EndFunction

; Actual start for unit testing
Event OnEffectFinish(Actor akTarget, Actor akCaster)
	If (OpenPapyrusTestRunning.GetValue() != 0)
		Debug.notification("Open Papyrus Unit tests are already running!")
		Return
	EndIf
	OpenPapyrusTestRunning.SetValueInt(1)

	bool RunCrashyTests = false

	Int aiButton = OpenPapyrusTestOptions.Show()
	If (aiButton == 0) ; Run All Tests
		RunCrashyTests = true
	ElseIf (aiButton == 1) ; Run all without crashy
	ElseIf (aiButton == 2) ; Cancel
		OpenPapyrusTestRunning.SetValueInt(0)
		Return
	EndIf

	; Runs the tests
	SetupForTests()
	RunVanillaTestSuite()
	RunOpenPapyrusTestSuite()
	if (RunCrashyTests)
		RunCrashyTestSuite()
	endif
	ReportResults()
	TeardownAfterTests()
	OpenPapyrusTestRunning.SetValueInt(0)
EndEvent
