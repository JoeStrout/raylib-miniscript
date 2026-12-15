#!/usr/bin/env miniscript

// gen_wiki.ms - Generates one wiki page per API in the raylib-miniscript wiki.
//
// Pages are placed in folders by module under the wiki directory,
// and named like "raylib.Vector3Angle.md", "file.curdir.md", etc.
//
// Run from the project root directory.

import "stringUtil"

wikiDir = "../raylib-miniscript.wiki"

// ---------------------------------------------------------------------------
// Return-type detection: scan C++ source blocks for IntrinsicResult patterns.
// ---------------------------------------------------------------------------

// Classify a single line containing "return IntrinsicResult...".
// Returns a type string ("null","number","string","list","map") or null if
// the line contains no IntrinsicResult call.
classifyReturnLine = function(line)
	line = line.trim
	if line.contains("IntrinsicResult::Null") then return "null"
	if line.contains("IntrinsicResult::Bool(") then return "number"
	if line.contains("IntrinsicResult::One") or line.contains("IntrinsicResult::Zero") then return "number"
	if not line.contains("IntrinsicResult(") then return null
	parts = line.split("IntrinsicResult(")
	if parts.len < 2 then return null
	arg = parts[1]
	if arg.startsWith("Vector2ToValue") then return "list"
	if arg.startsWith("Vector3ToValue") then return "list"
	if arg.startsWith("Vector4ToValue") then return "list"
	if arg.contains("ToValue") then return "map"
	if arg.contains("Class()") then return "map"
	if arg.startsWith("DynamicMap(") or arg.contains(".AsMap()") then return "map"
	if arg.startsWith("DynamicList(") then return "list"
	if arg.contains("? Value::one : Value::zero") then return "number"
	// Methods that return their receiver (for chaining); every class here is a map.
	if arg.startsWith("context.GetVar(""self"")") then return "map"
	if arg.startsWith("self)") then return "map"
	if arg.startsWith("String(") then return "string"
	if arg.startsWith("Value(""") then return "string"
	if arg.startsWith("Value::emptyString") then return "string"
	if arg.startsWith("Value::null") then return "null"
	if arg.startsWith("Value::zero") then return "number"
	if arg.startsWith("Value::one") then return "number"
	if arg.startsWith("Value::Truth(") then return "number"
	if arg.startsWith("(int)") then return "number"
	if arg.startsWith("(double)") then return "number"
	if arg.startsWith("(float)") then return "number"
	if arg.startsWith("-") then return "number"
	if arg.len > 0 and arg[0] >= "0" and arg[0] <= "9" then return "number"
	// Unknown – caller will apply secondary heuristics
	return null
end function

// Infer the return type from a block of C++ lines (the code between
// Intrinsic creation and its SetValue/Create registration).
//
// Strategy:
//   1. Skip conditional guard returns (lines starting with "if (").
//   2. Last classified non-null main return wins.
//   3. If only unclassified main returns exist (hasAmbiguous), use a guard
//      return that produced a real value (not a number, which in a guard is
//      usually a failure sentinel), or failing that, scan the block for
//      variable type declarations as a secondary hint.
//   4. Falls back to "null" (void) if nothing is determinable.
inferReturnType = function(block)
	mainRetType = "null"
	guardRetType = null
	hasAmbiguous = false
	for line in block
		lt = line.trim
		// A one-line lambda that hands off to a helper returns *something*,
		// though we cannot tell what from here.
		if lt.contains("INTRINSIC_LAMBDA { return ") and not lt.contains("return IntrinsicResult") then
			hasAmbiguous = true
			continue
		end if
		if not lt.contains("return IntrinsicResult") then continue
		// Set conditional guard returns aside: "if (...) return ..."
		if lt.startsWith("if (") or lt.startsWith("if(") then
			t = classifyReturnLine(line)
			if t == "map" or t == "list" or t == "string" then guardRetType = t
			continue
		end if
		t = classifyReturnLine(line)
		if t == null then
			hasAmbiguous = true
		else if t != "null" then
			mainRetType = t
		end if
	end for
	// If no main return type found but there were unclassified returns,
	// look for a value-producing guard, then local variable declarations.
	if mainRetType == "null" and hasAmbiguous then
		if guardRetType != null then return guardRetType
		for line in block
			lt = line.trim
			if lt.startsWith("ValueList ") then return "list"
			if lt.contains("= StringList(") then return "list"
			if lt.startsWith("ValueDict result") then return "map"
			if lt.startsWith("String result") or lt.startsWith("String str") then return "string"
		end for
		return "number"   // fallback: returns something but can't classify
	end if
	return mainRetType
end function

// apiReturnType: section heading -> {apiName: returnType}, populated by
// scanning C++ source files below.  Keyed by section because names repeat
// across classes (RawData.resize and Matrix.resize return different things).
apiReturnType = {}

// Pre-scan a file for named "static IntrinsicResult funcName(Context ...)" functions.
// Returns a map of funcName -> returnType.
// These are used when registrations use function pointers (i->code = &funcName;).
prescanFunctions = function(lines)
	funcTypes = {}
	currentFunc = ""
	currentBlock = []
	for line in lines
		trimmed = line.trim
		// Detect function definition:  static IntrinsicResult funcName(Context ...
		// Handle both "Context *context" and "Context* context" spacing styles.
		m = trimmed.match("static IntrinsicResult {name}(Context{rest}")
		if m and m.name != "" then
			if currentFunc != "" then
				funcTypes[currentFunc] = inferReturnType(currentBlock)
			end if
			currentFunc = m.name
			currentBlock = [line]
			continue
		end if
		if currentFunc != "" then
			currentBlock.push line
			// A lone "}" at the start of the line ends the function body
			if line == "}" then
				funcTypes[currentFunc] = inferReturnType(currentBlock)
				currentFunc = ""
				currentBlock = []
			end if
		end if
	end for
	if currentFunc != "" then
		funcTypes[currentFunc] = inferReturnType(currentBlock)
	end if
	return funcTypes
end function

// Scan a module-variable binding file.
// Looks for blocks of code ending with:  moduleVar.SetValue("name", ...)
// Also handles function-pointer registrations (i->code = &funcName;).
// Results go into the map `types` (apiName -> returnType).
scanBindingFile = function(path, moduleVar, types)
	lines = file.readLines(path)
	if not lines then return
	// Pre-scan named functions in case this file uses function pointers
	funcTypes = prescanFunctions(lines)
	block = []
	codeRef = ""   // name of function referenced via ->code = &funcName
	for line in lines
		trimmed = line.trim
		// Track function-pointer registrations, in any of the spellings the
		// source uses: the older "i->code = &funcName;" and the current
		// "i.set_Code(&funcName);".  An inline lambda registration opens with
		// "i.set_Code(INTRINSIC_LAMBDA {" and has no closing ");" on the line,
		// so it cannot match here -- those are read from the block instead.
		m = trimmed.match("{var}->code = &{funcName};")
		if not m then m = trimmed.match("{var}->code = {funcName};")
		if not m then m = trimmed.match("{var}.set_Code(&{funcName});")
		if not m then m = trimmed.match("{var}.set_Code({funcName});")
		if m then codeRef = m.funcName
		// Each new Intrinsic::Create starts a fresh block (prevents the first
		// API from accumulating the entire top of the file as its block).
		if trimmed.contains("Intrinsic::Create(") then
			block = []
		end if
		// Check for SetValue registration (two common forms)
		m = trimmed.match(moduleVar + ".SetValue(""{name}"", {rest}")
		if not m then m = trimmed.match(moduleVar + ".SetValue(String(""{name}""), {rest}")
		if m then
			retType = inferReturnType(block)
			// If block had no inline returns, try the referenced named function
			if retType == "null" and codeRef != "" and funcTypes.hasIndex(codeRef) then
				retType = funcTypes[codeRef]
			end if
			types[m.name] = retType
			block = []
			codeRef = ""
		else
			block.push line
		end if
	end for
end function

// Scan a global-intrinsics file.
// Looks for blocks bounded by:  Intrinsic::Create("name");
// Results go into the map `types` (apiName -> returnType).
scanGlobalFile = function(path, types)
	lines = file.readLines(path)
	if not lines then return
	block = []
	currentName = ""
	for line in lines
		trimmed = line.trim
		m = trimmed.match("{prefix}Intrinsic::Create(""{name}"");")
		if m and m.name != "" then
			if currentName != "" then
				types[currentName] = inferReturnType(block)
			end if
			currentName = m.name
			block = []
		else
			block.push line
		end if
	end for
	if currentName != "" then
		types[currentName] = inferReturnType(block)
	end if
end function

// ---------------------------------------------------------------------------
// Section configuration
// Each entry:  heading -> [folder, prefix, cppFile, moduleVar, isGlobal]
// isGlobal: 1 = use global-intrinsics scanner; 0 = use binding-file scanner
// ---------------------------------------------------------------------------
sectionConfig = {}
sectionConfig["RMath"]             = ["RMath",      "raylib",     "src/RMath.cpp",          "raylibModule",    0]
sectionConfig["RShapes"]           = ["RShapes",    "raylib",     "src/RShapes.cpp",         "raylibModule",    0]
sectionConfig["RModels"]           = ["RModels",    "raylib",     "src/RModels.cpp",         "raylibModule",    0]
sectionConfig["RTextures"]         = ["RTextures",  "raylib",     "src/RTextures.cpp",       "raylibModule",    0]
sectionConfig["RText"]             = ["RText",      "raylib",     "src/RText.cpp",           "raylibModule",    0]
sectionConfig["RCore"]             = ["RCore",      "raylib",     "src/RCore.cpp",           "raylibModule",    0]
sectionConfig["RAudio"]            = ["RAudio",     "raylib",     "src/RAudio.cpp",          "raylibModule",    0]
sectionConfig["Global Intrinsics"] = ["globals",    "global",     "src/MoreIntrinsics.cpp",  "",                1]
sectionConfig["file module"]       = ["file",       "file",       "src/FileModule.cpp",      "fileModule",      0]
sectionConfig["FileHandle"]        = ["FileHandle", "FileHandle", "src/FileModule.cpp",      "fileHandleClass", 0]
sectionConfig["http module"]       = ["http",       "http",       "src/HttpModule.cpp",      "httpMap",         0]
sectionConfig["joystick module"]   = ["joystick",   "joystick",   "src/JoystickModule.cpp",  "joystickMap",     0]
sectionConfig["RawData"]           = ["RawData",    "RawData",    "src/RawData.cpp",         "rawDataClass",    0]
sectionConfig["Matrix"]            = ["Matrix",     "Matrix",     "src/MatrixClass.cpp",     "matrixClass",     0]
sectionConfig["physicsCore"]       = ["physicsCore", "physicsCore", "src/PhysicsCore.cpp",   "physicsModule",   0]
sectionConfig["Interp"]            = ["Interp",     "Interp",     "src/InterpModule.cpp",    "interpClass",     0]

// Return types the scanner can't infer, e.g. when the intrinsic's code is a
// separate function attached with set_Code(&fn) rather than an inline lambda.
returnTypeOverrides = {
	"import": "map",
	"getGlobal": "any",          // Interp: whatever the child's global holds
	"lastResult": "any",
	"error": "string",           // Interp: Value(DescribeError(...))
	"takeOutput": "string",      // Interp: Value(String)
	"standardOutput": "function",
	"errorOutput": "function",
	"implicitOutput": "function" }

// Scan all source files.
print "Scanning C++ source files for return types..."
typeCount = 0
for heading in sectionConfig.indexes
	cfg = sectionConfig[heading]
	cppFile = cfg[2]
	moduleVar = cfg[3]
	isGlobal = cfg[4]
	types = {}
	if isGlobal then
		scanGlobalFile(cppFile, types)
	else
		scanBindingFile(cppFile, moduleVar, types)
	end if
	apiReturnType[heading] = types
	// Not types.len: a class with a method named "len" (RawData) would
	// answer with that entry instead of the count.
	typeCount += types.indexes.len
end for
print "  Found return types for " + typeCount + " APIs."

// ---------------------------------------------------------------------------
// Parameter parsing from API_DOC.md table format
// e.g.  "**v1**=[0, 0], **v2**"  ->  [["v1","[0, 0]"], ["v2",""]]
// ---------------------------------------------------------------------------
parseParams = function(paramStr)
	result = []
	if paramStr.trim == "" then return result
	parts = paramStr.split("**")
	// parts[0] is text before first **, then alternating name / after
	i = 1
	while i < parts.len - 1
		name = parts[i]
		after = parts[i + 1]
		defaultVal = ""
		if after.startsWith("=") then
			defaultVal = after[1:]
			// Strip trailing separator (", " that leads into next param)
			if defaultVal.endsWith(", ") then defaultVal = defaultVal[:-2]
			if defaultVal.endsWith(",") then defaultVal = defaultVal[:-1]
		end if
		result.push [name, defaultVal.trim]
		i += 2
	end while
	return result
end function

// ---------------------------------------------------------------------------
// Preserving hand-written content
//
// Everything above the Notes section is derived from the C++ source and is safe
// to rewrite.  Everything below it is written by hand -- notes, examples,
// caveats -- and regenerating must never destroy it.  So we read the existing
// page first and carry its hand-written part across unchanged.
// ---------------------------------------------------------------------------

// The "## " headings this script generates itself.  The first heading that is
// NOT one of these marks the start of hand-written content.
generatedHeadings = ["Parameters", "Return value"]

// Everything from the first hand-written heading to the end of the file.
// Returns [] for a page that does not exist yet or has none.
readPageTail = function(path)
	lines = file.readLines(path)
	if lines == null then return []
	i = 0
	for line in lines
		if line.startsWith("## ") and generatedHeadings.indexOf(line[3:].trim) == null then
			return lines[i:]
		end if
		i += 1
	end for
	return []
end function

// Overview files are shaped differently: a heading, then a generated table.
// Their first heading is the section name, so the rule above would preserve the
// whole file and the table would never update.  Here the hand-written part is
// whatever follows the last table row instead.
readOverviewTail = function(path)
	lines = file.readLines(path)
	if lines == null then return []
	lastRow = -1
	i = 0
	for line in lines
		if line.startsWith("|") then lastRow = i
		i += 1
	end for
	if lastRow < 0 then return []
	tail = lines[lastRow + 1:]
	// Drop leading blanks; the table below writes its own separating line.
	while tail.len > 0 and tail[0].trim == ""
		tail.pull
	end while
	return tail
end function

// ---------------------------------------------------------------------------
// Overview file generation (one per folder)
// Writes {folder}/{folder}.md with the full table, names linked to their pages.
// ---------------------------------------------------------------------------
writeOverview = function(folder, heading, rows)
	if rows.len == 0 then return
	overviewPath = file.child(file.child(wikiDir, folder), folder + ".md")
	tail = readOverviewTail(overviewPath)
	lines = []
	lines.push "## " + heading
	lines.push ""
	lines.push "|Name | Parameters | Purpose |"
	lines.push "|-----|------------|---------|"
	for row in rows
		lines.push row
	end for
	lines.push ""
	for t in tail
		lines.push t
	end for
	file.writeLines(overviewPath, lines)
end function

// ---------------------------------------------------------------------------
// Wiki page generation
// ---------------------------------------------------------------------------
generatePage = function(apiName, params, purpose, retType, pagePath)
	lines = []

	// Opening description (no heading)
	if purpose == "" then purpose = apiName
	lines.push purpose
	lines.push ""

	// Parameters
	lines.push "## Parameters"
	lines.push ""
	if params.len == 0 then
		lines.push "None."
	else
		lines.push "|Parameter | Default Value | Note |"
		lines.push "|-----|------------|---------|"
		for p in params
			lines.push "|" + p[0] + " | " + p[1] + " | |"
		end for
	end if
	lines.push ""

	// Return value
	lines.push "## Return value"
	lines.push ""
	if retType == "null" then
		lines.push "None."
	else
		lines.push "|Condition |Return Value|"
		lines.push "|------|------|"
		lines.push "|(always) |" + retType + "|"
	end if
	lines.push ""

	// Notes and anything after them: keep whatever is already on the page.
	tail = readPageTail(pagePath)
	if tail.len == 0 then
		lines.push "## Notes"
		lines.push ""
	else
		for t in tail
			lines.push t
		end for
	end if

	return lines
end function

// ---------------------------------------------------------------------------
// Main: read API_DOC.md, create folders, write pages.
// ---------------------------------------------------------------------------

// Verify wiki dir exists
if not file.info(wikiDir) then
	print "Wiki directory not found: " + wikiDir
	exit
end if

docLines = file.readLines("API_DOC.md")
if not docLines then
	print "Could not read API_DOC.md"
	exit
end if

currentHeading = ""
currentFolder = ""
currentPrefix = ""
overviewRows = []    // rows accumulated for the current section's overview file
pageCount = 0
overviewCount = 0

for line in docLines
	// Section heading?
	if line.startsWith("## ") then
		// Flush the previous section's overview before switching.
		if currentHeading != "" then
			writeOverview(currentFolder, currentHeading, overviewRows)
			overviewCount += 1
		end if
		overviewRows = []
		currentHeading = line[3:].trim
		if sectionConfig.hasIndex(currentHeading) then
			cfg = sectionConfig[currentHeading]
			currentFolder = cfg[0]
			currentPrefix = cfg[1]
			// Ensure the wiki sub-folder exists
			folderPath = file.child(wikiDir, currentFolder)
			if not file.info(folderPath) then
				file.makedir(folderPath)
				print "  Created folder: " + folderPath
			end if
		else
			currentHeading = ""
		end if
		continue
	end if

	if currentHeading == "" then continue
	if not line.startsWith("|") then continue
	// Skip table header and separator rows
	if line.startsWith("|Name") or line.startsWith("|-----") or line.startsWith("|---") then continue

	parts = line.split("|")
	if parts.len < 4 then continue

	apiName = parts[1].trim
	paramStr = parts[2].trim
	purpose  = parts[3].trim

	if apiName == "" then continue

	// Determine return type
	retType = "null"
	sectionTypes = apiReturnType[currentHeading]
	if sectionTypes.hasIndex(apiName) then retType = sectionTypes[apiName]
	if returnTypeOverrides.hasIndex(apiName) then retType = returnTypeOverrides[apiName]

	// Parse parameters
	params = parseParams(paramStr)

	// Generate and write individual page
	pageName = currentPrefix + "." + apiName + ".md"
	pagePath = file.child(file.child(wikiDir, currentFolder), pageName)
	pageContent = generatePage(apiName, params, purpose, retType, pagePath)
	file.writeLines(pagePath, pageContent)
	pageCount += 1

	// Accumulate a linked row for this section's overview file.
	// Name cell becomes a wiki link: [Name](prefix.Name)
	linkName = "[" + apiName + "](" + currentPrefix + "." + apiName + ")"
	overviewRows.push "|" + linkName + " |" + paramStr + " |" + purpose + " |"
end for

// Flush the final section's overview.
if currentHeading != "" then
	writeOverview(currentFolder, currentHeading, overviewRows)
	overviewCount += 1
end if

// ---------------------------------------------------------------------------
// Sidebar: the "## Extensions" list links every non-raylib section's overview.
// The rest of _Sidebar.md is written by hand, and kept as it is.
// ---------------------------------------------------------------------------
updateSidebar = function
	sidebarPath = file.child(wikiDir, "_Sidebar.md")
	lines = file.readLines(sidebarPath)
	if lines == null then
		print "Could not read " + sidebarPath + "; sidebar not updated"
		return
	end if
	start = lines.indexOf("## Extensions")
	if start == null then
		print "No '## Extensions' heading in " + sidebarPath + "; sidebar not updated"
		return
	end if
	// The list runs to the next heading, or the end of the file.
	stop = start + 1
	while stop < lines.len and not lines[stop].startsWith("#")
		stop += 1
	end while

	pairs = []
	for cfg in sectionConfig.values
		if cfg[1] == "raylib" then continue
		pairs.push [cfg[0].lower, cfg[0]]
	end for
	pairs.sort 0
	newList = ["## Extensions", ""]
	for p in pairs
		newList.push "- [" + p[1] + "](" + p[1] + ")"
	end for
	if stop < lines.len then newList += ["", ""]   // spacing before the next heading

	lines = lines[:start] + newList + lines[stop:]
	file.writeLines(sidebarPath, lines)
	print "Updated Extensions list in " + sidebarPath + " (" + pairs.len + " entries)"
end function
updateSidebar

print ""
print "Generated " + pageCount + " wiki pages and " + overviewCount + " overview files."
