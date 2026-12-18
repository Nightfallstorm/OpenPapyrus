# This document covers contributing unit tests, how they work and how to contribute

## How to run the test suite

- Install the `unit-test` folder as a mod, either by building the repo, or by zipping it by hand (see below)
- On startup, the Quest script starts and gives the player an `Open Papyrus Unit Test` lesser power (Magic Menu -> Powers)
- Activating this power activates the `OpenPapyrusTestSuite` script to start the test logic
- A prompt is shown to the player, for whether to run all tests, all tests except crashy (see below) or cancel
- After selecting a valid option, the unit tests will run one by one
- Results are printed in Papyrus debug logs as each test runs, to:
  - Windows: `C:\Users\USERNAME\Documents\My Games\Skyrim Special Edition\Logs\Script\User\OpenPapyrus_Test_Results.0.log`
  - Linux: `PROTON_PREFIX_LOCATION/pfx/drive_c/users/steamuser/Documents/My Games/Skyrim Special Edition/Logs/Script/User/OpenPapyrus_Test_Results.0.log`
  - VR: Linux or Windows, swapping out `Skyrim Special Edition` for `Skyrim VR`

```
[12/18/2026 - 02:36:58PM] OpenPapyrus_Test_Results log opened (PC)
[12/18/2026 - 02:36:58PM] ---------------------------------- TEST START ------------------------------------------
[12/18/2026 - 02:36:58PM] Vanilla_NumberLogic            [TEST_IntOverflow]                                       PASSED
[12/18/2026 - 02:36:58PM] OpenPapyrus_FunctionCall       [TEST_RecursionLimit]                                    PASSED
[12/18/2026 - 02:36:58PM] Crashy_NumberLogic             [TEST_DivideByZero]                                      PASSED
[12/18/2026 - 02:36:58PM] Crashy_NumberLogic             [TEST_MinIntDivideByNegativeOne]                         PASSED
[12/18/2026 - 02:36:58PM] Results: 4 / 4 PASSED
[12/18/2026 - 02:36:58PM] ---------------------------------- TEST END --------------------------------------------
[12/18/2026 - 02:36:58PM] Log closed

```  

- On finish, a message box is shown listing how many tests passed and how many total tests were run
  
### Requirements
- Every requirement of Open Papyrus (at time of writing, that is SKSE)
- Knowledge of `git` to commit and push changes, for contributing
- Knowledge of GitHub to fork this repo, commit changes, and PR upstream, for contributing
- Specific Papyrus INI options must be enabled in `Skyrim.ini`

```
[Papyrus]
bEnableLogging=1
bEnableTrace=1
bLoadDebugInformation=1
```

Both SKSE and Vanilla scripts (specifically the form types like Spell, Quest, etc.) are expected to be available as script
files when re-compiling the scripts in this folder.

## How to contribute

Each test suite is under one of three prefixes: `Vanilla`, `OpenPapyrus`, and `Crashy`

- Vanilla: Any set of unit tests that passes in vanilla. Ensures Open Papyrus keeps parity with Vanilla
- Open Papyrus: Any set of unit tests that passes with Open Papyrus. These are typically Open Papyrus improvements, such as large arrays or recursion depth
- Crashy: Any set of unit tests that can crash the game on failure. Can pass in Vanilla or Open Papyrus, kept separate for safety!

### Adding a unit test suite
For adding a single unit test to an existing test suite, see below!

For adding a set of unit tests that doesn't fit in any existing suite script:

- Add the new unit test suite file: `XXX_MySuiteCategoryTest.psc` // Stick to the format of other test suites
- In that test suite, set up the initial skeleton:
  
```papyrus
Scriptname XXX_MySuiteCategoryTest

Function RunSuite(OpenPapyrusTestSuite akSuite) Global
	akSuite.RunTest("XXX_MySuiteCategory", "TEST_MyUnitTest", TEST_MyUnitTest())
EndFunction

Bool Function TEST_MyUnitTest() Global
    ; Do the test logic. Every unit test returns true for PASSED, false for FAILED
EndFunction
```

- Link the new test suite into `OpenPapyrusTestSuite.psc`:
  
```papyrus
; Set of vanilla test scripts "Vanilla_XYZTest"
; Covers tests that pass in vanilla VM
Function RunVanillaTestSuite()
	; Insert suite into here for vanilla test suites ("XXX_MySuiteCategoryTest.RunSuite(self)")
EndFunction

; Set of Open Papyrus test scripts "OpenPapyrus_XYZTest"
; Covers tests that pass in OpenPapyrus, but wouldn't pass in vanilla
Function RunOpenPapyrusTestSuite()
	; Insert suite into here for Open Papyrus test suites ("XXX_MySuiteCategoryTest.RunSuite(self)")
EndFunction

; Set of Crashy test scripts "Crashy_XYZTest"
; Covers tests that can cause crashes on failure, vanilla or otherwise
Function RunCrashyTestSuite()
	; Insert suite into here for Crashy test suites ("XXX_MySuiteCategoryTest.RunSuite(self)")
EndFunction
```

- Compile `OpenPapyrusTestSuite` and the new test suite script into PEX
- See "Adding a unit test" category for more specific details on each unit test
- Finally, commit the `PSC` and `PEX` changes and make a PR!
  
Expect the possibility of merge conflicts when multiple people are committing their own test suites. In those cases
you may be asked to rebase and re-compile the affected scripts

### Adding a unit test
For a unit test that fits within an existing test suite script:

- Add the new unit test function:
  
```papyrus
; Fits in `Vanilla_NumberLogicTest.psc`, this is just an example not a real test!
Bool Function TEST_FloatMinimumEquality() Global 
	Float firstFloat = 0.00000001
	Float secondFloat = 0.0000002
	Return firstFloat == secondFloat ; Floats are equal if within 0.0001 
EndFunction
```

- Link it to the test suite in the script alongside the existing tests:
  
```papyrus
Function RunSuite(OpenPapyrusTestSuite akSuite) Global
	akSuite.RunTest("Vanilla_NumberLogic", "TEST_IntOverflow", TEST_IntOverflow()) ; Existing test
	akSuite.RunTest("Vanilla_NumberLogic", "TEST_FloatMinimumEquality", TEST_FloatMinimumEquality()) ; New test!
EndFunction
```

- Compile the updated script into its PEX format, and test it!
  - Vanilla test suite scripts must pass in Vanilla, they don't have to pass in Open Papyrus
  - Open Papyrus test suites must pass in Open Papyrus. This is only for Open Papyrus improvements, so vanilla is expected to fail these
  - Crashy test suites in general should pass in Open Papyrus, or at least be something that Open Papyrus should fix
  - These test scripts serve as the real unit tests for future Open Papyrus changes, and regressions are measured against them

Expect the possibility of merge conflicts when multiple people are committing their own unit tests in the same script. In those cases
you may be asked to rebase and re-compile the affected scripts

## Constraints
These are the constraints for unit tests. Breaking these constraints will not be automatically rejected, but a strong reason
is needed for unit tests going outside these constraints:

- No reliance or dependency on any outside mod, with the exception of mods required by Open Papyrus
- Use hardcoded form IDs in unit tests over properties. Label using the editor ID (or a good name) what each form ID refers to
- Use `Skyrim.esm` forms when needed
- Do not change the `OpenPapyrusUnitTest` plugin, or add new plugins. Plugins are not source-visible which makes reviewing difficult

## How to test without building the repo
This README is targeted to Papyrus modders who may not have the tools for building C++ SKSE plugins. The unit test can
be built by hand

The `unit-test` contents can be zipped, and all the contents are laid out exactly like a typical mod would. Simply zip the
contents and install it in your mod manager of choice to have it up and running!

Similarly, if changes are made within that installed unit test mod, re-add those changes back into `unit-test` to commit with `git`