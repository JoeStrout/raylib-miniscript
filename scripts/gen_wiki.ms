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

// C++ types of local variables, and the MiniScript type each converts to.
localTypes = [
	["String", "string"], ["const char*", "string"], ["const char *", "string"],
	["char*", "string"], ["char *", "string"],
	["ValueList", "list"], ["ValueDict", "map"],
	["int", "number"], ["unsigned int", "number"], ["long", "number"], ["size_t", "number"],
	["float", "number"], ["double", "number"], ["bool", "number"] ]

// Find the type of a local variable from its declaration in the given block
// of C++ lines.  Returns null if it can't be determined.
classifyLocal = function(name, block)
	if name == "err" then return "null"   // an error, not a result
	for line in block
		lt = line.trim
		if lt.startsWith("Value " + name + " = ") then
			return classifyExpr(lt[("Value " + name + " = ").len:], block)
		end if
		for pair in localTypes
			decl = pair[0] + " " + name
			if pair[0].endsWith(" *") then decl = pair[0] + name
			if not lt.startsWith(decl) then continue
			rest = lt[decl.len:]
			if rest == "" or " ;=(,".contains(rest[0]) then return pair[1]
		end for
	end for
	return null
end function

// Classify a single line containing "return IntrinsicResult...", given the
// block of lines it is in (for looking up local variables).
// Returns a type string ("null","number","string","list","map") or null if
// the line contains no IntrinsicResult call, or one we can't classify.
classifyReturnLine = function(line, block)
	line = line.trim
	if line.contains("IntrinsicResult::Null") then return "null"
	if line.contains("IntrinsicResult::Bool(") then return "number"
	if line.contains("IntrinsicResult::One") or line.contains("IntrinsicResult::Zero") then return "number"
	if not line.contains("IntrinsicResult(") then return null
	parts = line.split("IntrinsicResult(")
	if parts.len < 2 then return null
	return classifyExpr(parts[1], block)
end function

// Classify a C++ expression (which may have trailing punctuation, such as the
// closing parenthesis of the call it was found in).
classifyExpr = function(arg, block)
	if arg.startsWith("ErrorTypes::") then return "null"
	if arg.contains("ToValue") or arg.startsWith("BytesToRawDataValue(") then return "map"
	if arg.contains("Class()") then return "map"
	if arg.startsWith("DynamicMap(") or arg.contains(".AsMap()") then return "map"
	if arg.startsWith("DynamicList(") then return "list"
	if arg.contains("? Value::one : Value::zero") then return "number"
	// Methods that return their receiver (for chaining); every class here is a map.
	if arg.startsWith("context.GetVar(""self"")") then return "map"
	if arg.startsWith("self)") then return "map"
	if arg.startsWith("String(") then return "string"
	if arg.startsWith("""") then return "string"
	if arg.startsWith("Value(") then return classifyExpr(arg[6:], block)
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
	// A local variable, alone or starting a larger expression ("path + name")
	i = 0
	while i < arg.len and (arg[i] == "_" or arg[i].upper != arg[i].lower or "0123456789".contains(arg[i]))
		i += 1
	end while
	if i > 0 and i < arg.len and ("),;".contains(arg[i]) or arg[i:].startsWith(" + ")) then
		return classifyLocal(arg[:i], block)
	end if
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
			t = classifyReturnLine(line, block)
			if t == "map" or t == "list" or t == "string" then guardRetType = t
			continue
		end if
		t = classifyReturnLine(line, block)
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

// Return whether the given block of C++ lines can return null to the script.
canReturnNull = function(block)
	for line in block
		lt = line.trim
		if lt == "" or lt.startsWith("//") then continue
		if lt.contains("return IntrinsicResult::Null") then return true
	end for
	return false
end function

// Return whether the given block of C++ lines can return an error value to
// the script, either directly or by returning the result of one of errorFuncs
// (a map keyed by function name).  The error every Matrix method returns when
// self isn't a Matrix is ignored, as it would only clutter every page.
canReturnError = function(block, errorFuncs)
	prev = ""
	for line in block
		lt = line.trim
		if lt == "" or lt.startsWith("//") then continue
		if lt.contains("return IntrinsicResult(ErrorTypes::") then return true
		if lt.contains("return IntrinsicResult(err)") and not prev.contains("SelfMatrix(") then return true
		for name in errorFuncs.indexes
			if lt.contains("return " + name + "(") then return true
		end for
		prev = lt
	end for
	return false
end function

// Find the functions in a source file that can return an error value.
// Returns a map with their names as keys.  A helper must come before the
// functions that use it, as C++ requires anyway.
prescanErrorFuncs = function(lines)
	errorFuncs = {}
	currentFunc = ""
	currentBlock = []
	for line in lines
		if line.startsWith("static IntrinsicResult ") and line.contains("(") and not line.trim.endsWith(";") then
			currentFunc = line["static IntrinsicResult ".len : line.indexOf("(")]
			currentBlock = []
		else if line == "}" and currentFunc != "" then
			if canReturnError(currentBlock, errorFuncs) then errorFuncs[currentFunc] = true
			currentFunc = ""
		else if currentFunc != "" then
			currentBlock.push line
		end if
	end for
	return errorFuncs
end function

// apiReturnType: section heading -> {apiName: returnType}, populated by
// scanning C++ source files below.  Keyed by section because names repeat
// across classes (RawData.resize and Matrix.resize return different things).
apiReturnType = {}

// apiNullable: section heading -> {apiName: true} for APIs that can return null.
apiNullable = {}

// apiFallible: likewise, for APIs that can return an error value.
apiFallible = {}

// Pre-scan a file for named "static IntrinsicResult funcName(Context ...)" functions.
// Returns a map of funcName -> returnType.
// These are used when registrations use function pointers (i->code = &funcName;).
prescanFunctions = function(lines, nullable)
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
				if canReturnNull(currentBlock) then nullable[currentFunc] = true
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
				if canReturnNull(currentBlock) then nullable[currentFunc] = true
				currentFunc = ""
				currentBlock = []
			end if
		end if
	end for
	if currentFunc != "" then
		funcTypes[currentFunc] = inferReturnType(currentBlock)
		if canReturnNull(currentBlock) then nullable[currentFunc] = true
	end if
	return funcTypes
end function

// Scan a module-variable binding file.
// Looks for blocks of code ending with:  moduleVar.SetValue("name", ...)
// Also handles function-pointer registrations (i->code = &funcName;).
// Results go into the map `types` (apiName -> returnType).
scanBindingFile = function(path, moduleVar, types, nullable, fallible)
	lines = file.readLines(path)
	if not lines then return
	// Pre-scan named functions in case this file uses function pointers
	funcNullable = {}
	errorFuncs = prescanErrorFuncs(lines)
	funcTypes = prescanFunctions(lines, funcNullable)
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
			if canReturnNull(block) or funcNullable.hasIndex(codeRef) then nullable[m.name] = true
			if canReturnError(block, errorFuncs) or errorFuncs.hasIndex(codeRef) then fallible[m.name] = true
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
scanGlobalFile = function(path, types, nullable, fallible)
	lines = file.readLines(path)
	if not lines then return
	funcNullable = {}
	errorFuncs = prescanErrorFuncs(lines)
	funcTypes = prescanFunctions(lines, funcNullable)
	block = []
	currentName = ""
	for line in lines
		trimmed = line.trim
		m = trimmed.match("{prefix}Intrinsic::Create(""{name}"");")
		if m and m.name != "" then
			if currentName != "" then
				types[currentName] = inferReturnType(block)
				if canReturnNull(block) then nullable[currentName] = true
				if canReturnError(block, errorFuncs) then fallible[currentName] = true
			end if
			currentName = m.name
			block = []
		else
			m = trimmed.match("{var}.set_Code(&{funcName});")
			if m and currentName != "" and funcTypes.hasIndex(m.funcName) then
				types[currentName] = funcTypes[m.funcName]
				if funcNullable.hasIndex(m.funcName) then nullable[currentName] = true
				if errorFuncs.hasIndex(m.funcName) then fallible[currentName] = true
				currentName = ""
			end if
			block.push line
		end if
	end for
	if currentName != "" then
		types[currentName] = inferReturnType(block)
		if canReturnNull(block) then nullable[currentName] = true
		if canReturnError(block, errorFuncs) then fallible[currentName] = true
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

// Return types the scanner can't infer, by section heading.
reduceType = "number, or a Matrix if axis is given"
returnTypeOverrides = {
	"Global Intrinsics": {
		"Interp": "map",
		"autoUnload": "map",
		"env": "map",
		"import": "map",
		"shellArgs": "list" },
	"file module": {
		"curdir": "string" },
	"http module": {
		"post": "string" },
	"RawData": {
		"utf8": "string" },
	"Matrix": {
		"sum": reduceType,
		"sumOfSquares": reduceType,
		"max": reduceType,
		"min": reduceType,
		"argmax": reduceType,
		"argmin": reduceType },
	"Interp": {
		"getGlobal": "any",          // whatever the child's global holds
		"lastResult": "any",
		"error": "string",           // Value(DescribeError(...))
		"standardOutput": "function",
		"errorOutput": "function",
		"implicitOutput": "function" } }

// When each API returns null, by section heading.  An API the scanner finds
// can return null, but which isn't listed here, is described as "on failure".
// An entry of null means it never does in practice, whatever the scanner finds.
nullConditions = {
	"Global Intrinsics": {
		"hostMemory": "if this platform can't report it",
		"import": null },            // failures are errors
	"RCore": {
		"LoadVrStereoConfig": "on web (not supported)",
		"GetClipboardText": "if the clipboard holds no text",
		"CompressData": "if data is empty or invalid, or on failure",
		"DecompressData": "if the data is empty or invalid, or on failure",
		"DecodeDataBase64": "if text can't be decoded",
		"ComputeMD5": "if data is empty or invalid",
		"ComputeSHA1": "if data is empty or invalid",
		"ComputeSHA256": "if data is empty or invalid",
		"LoadFileText": "if the file can't be read",
		"LoadFileData": "if the file is empty or can't be read",
		"LoadAutomationEventList": "if the file can't be read, or on web (not supported)",
		"LoadRandomSequence": "if count is more than the number of values from min to max" },
	"RText": {
		"MakeFont": "if the lists are empty or differ in length, or the font is not valid",
		"GenImageFontAtlas": "if the lists are empty or differ in length",
		"LoadFontData": "if fileData is not a valid RawData",
		"TextReplaceAlloc": "if search is empty",
		"TextReplaceBetweenAlloc": "if begin or end is not found",
		"TextInsertAlloc": "if position is negative",
		"TextSplit": "if delimiter is empty" },
	"RTextures": {
		"GetPixelColor": "if srcPtr is not a valid RawData",
		"GetImageAlphaBorder": "if image is not a loaded image",
		"LoadImageAnim": "if the file can't be found",
		"LoadImageAnimFromMemory": "if the data is not a valid RawData" },
	"RShapes": {
		"CheckCollisionLines": "if the lines do not intersect" },
	"RModels": {
		"LoadModelFromMesh": "if the mesh is unloaded or already part of a model, or on failure",
		"GetMeshBuffer": "if the mesh is not loaded, or has no such data",
		"GetMaterialShader": "if material is not a loaded material",
		"GetModelMesh": "if the model is not loaded, or the index is out of range",
		"GetModelTransform": "if model is not a loaded model",
		"GetModelAnimationPose": "if the frame is out of range, or the animation has no poses" },
	"RAudio": {
		"CreateWave": "if the samples don't match the other parameters, or those are invalid",
		"LoadWaveSamples": "if wave is invalid" },
	"file module": {
		"info": "if the path does not exist" },
	"FileHandle": {
		"read": "if the file is not open for reading",
		"readLine": "at the end of the file" },
	"Interp": {
		"error": "if there is no error",
		"stackTrace": "if there is no error, or it is a compile error",
		"takeOutput": "if there is no output waiting",
		"standardOutput": "if none has been set (the default)",
		"errorOutput": "if none has been set (the default)",
		"implicitOutput": "if none has been set (the default)" } }

// When each API returns an error, by section heading; as for nullConditions.
errorConditions = {
	"Global Intrinsics": {
		"import": "if the library is not found or does not compile, or libname is empty or a path",
		"run": "if path is empty or the file can't be loaded, or in trusted code after the sandbox latch",
		"autoUnload": "if resource is not a raylib resource, is already unloaded, belongs to another resource, or is of a kind that can't be auto-unloaded" },
	"RTextures": {
		"ImageKernelConvolution": "if kernel is not a list of numbers or a square list of rows, or kernelSize does not match it" },
	"RModels": {
		"MakeMesh": "if the data is not valid, such as the wrong number of values for the number of vertices",
		"UpdateMeshBuffer": "if data is a list of values that don't fit the buffer's type" },
	"RAudio": {
		"UpdateSound": "if data is not a RawData, or frameCount is not greater than 0" },
	"Interp": {
		"dispose": "if this Interp is running, or is the trusted interpreter",
		"createTrusted": "if there is already a trusted interpreter, or the sandbox has latched",
		"post": "if this Interp has been disposed or is not the trusted interpreter, or message is not a string",
		"takeMessages": "if this Interp has been disposed or is not the trusted interpreter",
		"setGlobal": "if this Interp has been disposed, or is the trusted interpreter",
		"getGlobal": "if this Interp has been disposed, or is the trusted interpreter",
		"globalMap": "if this Interp has been disposed, or is the trusted interpreter",
		"setGlobals": "if this Interp has been disposed, or is the trusted interpreter",
		"lastResult": "if this Interp has been disposed, or is the trusted interpreter",
		"load": "if this Interp has been disposed, or is the trusted interpreter after the sandbox latch",
		"loadKeepingGlobals": "if this Interp has been disposed, or is the trusted interpreter after the sandbox latch",
		"replLine": "if this Interp has been disposed, or is the trusted interpreter after the sandbox latch",
		"runUntilDone": "if this Interp has been disposed, or is the trusted interpreter after the sandbox latch",
		"stop": "if this Interp has been disposed, or is the trusted interpreter after the sandbox latch",
		"needMoreInput": "if this Interp has been disposed",
		"done": "if this Interp has been disposed",
		"running": "if this Interp has been disposed",
		"exitRequested": "if this Interp has been disposed",
		"restartRequested": "if this Interp has been disposed",
		"exitCode": "if this Interp has been disposed",
		"error": "if this Interp has been disposed",
		"stackTrace": "if this Interp has been disposed",
		"takeOutput": "if this Interp has been disposed",
		"standardOutput": "if this Interp has been disposed",
		"errorOutput": "if this Interp has been disposed",
		"implicitOutput": "if this Interp has been disposed",
		"standardOutput=": "if this Interp has been disposed, or is the trusted interpreter, or the value is not a function or null",
		"errorOutput=": "if this Interp has been disposed, or is the trusted interpreter, or the value is not a function or null",
		"implicitOutput=": "if this Interp has been disposed, or is the trusted interpreter, or the value is not a function or null" },
	"file module": {
		"setdir": "if the directory can't be changed",
		"curdir=": "if the directory can't be changed",
		"children": "if the directory can't be read",
		"name": "if path is null",
		"parent": "if path is null",
		"child": "if either argument is null",
		"makedir": "if the directory can't be created",
		"move": "if the file can't be moved, or either path is null",
		"copy": "if the file can't be copied, or either path is null",
		"delete": "if the file can't be deleted, or path is null",
		"open": "if the file can't be opened, or path is null",
		"readLines": "if the file can't be read, or path is null",
		"writeLines": "if the file can't be written, or path is null",
		"loadRaw": "if the file can't be read, or path is null",
		"mountHost": "if the caller is not the trusted interpreter",
		"mountBytes": "if the caller is not the trusted interpreter, or data is not a RawData",
		"saveRaw": "if the file can't be written, path is null, or data is not a RawData" },
	"FileHandle": {
		"close": "if changes can't be saved",
		"write": "if the file is closed",
		"writeLine": "if the file is closed",
		"read": "if the file is closed",
		"readLine": "if the file is closed",
		"position": "if the file is closed",
		"seek": "if the file is closed",
		"position=": "if the file is closed",
		"atEnd": "if the file is closed" },
	"RawData": {
		"byte": "if offset is out of range, or the RawData has no buffer",
		"setByte": "if offset is out of range, or the RawData has no buffer",
		"sbyte": "if offset is out of range, or the RawData has no buffer",
		"setSbyte": "if offset is out of range, or the RawData has no buffer",
		"ushort": "if offset is out of range, or the RawData has no buffer",
		"setUshort": "if offset is out of range, or the RawData has no buffer",
		"short": "if offset is out of range, or the RawData has no buffer",
		"setShort": "if offset is out of range, or the RawData has no buffer",
		"uint": "if offset is out of range, or the RawData has no buffer",
		"setUint": "if offset is out of range, or the RawData has no buffer",
		"int": "if offset is out of range, or the RawData has no buffer",
		"setInt": "if offset is out of range, or the RawData has no buffer",
		"float": "if offset is out of range, or the RawData has no buffer",
		"setFloat": "if offset is out of range, or the RawData has no buffer",
		"double": "if offset is out of range, or the RawData has no buffer",
		"setDouble": "if offset is out of range, or the RawData has no buffer",
		"utf8": "if offset is out of range, or the RawData has no buffer",
		"setUtf8": "if offset is out of range, or the RawData has no buffer",
		"resize": "if bytes is negative, or the buffer can't be resized",
		"len=": "if the value is negative or not a number, or the buffer can't be resized",
		"copyFrom": "if src is not a RawData, an offset is out of range, bytes is less than -1, or this RawData's buffer is not valid" },
	"Matrix": {
		"ofSize": "if rows or columns is negative or not a number, the matrix would be too large, or initialValue is not a number (or a function returning one)",
		"identity": "if size is negative or not a number, or the matrix would be too large",
		"fromList": "if sourceList is not a list of numbers, or of equal-length lists of numbers",
		"fromRawData": "if rd is not a RawData, startPos is negative, dtype is unknown, or the data does not fit the shape or header",
		"getElem": "if row or column is out of range",
		"setElem": "if row or column is out of range, or value is not a number",
		"getRow": "if row is out of range",
		"setRow": "if row is out of range, or values is not a number or a list of the right length",
		"getColumn": "if column is out of range",
		"setColumn": "if column is out of range, or values is not a number or a list of the right length",
		"getSub": "if the block does not fit in the matrix, or out is not a Matrix or null",
		"setSub": "if m2 is not a Matrix, or does not fit at that position",
		"reshape": "if the new shape does not hold the same number of elements, or both dimensions are null",
		"resize": "if rows or columns is negative or not a number, or the matrix would be too large",
		"reserve": "if rows is negative or not a number, or the matrix would be too large",
		"removeRow": "if index is out of range",
		"removeRowFast": "if index is out of range",
		"equals": "if m2 is not a Matrix or a valid list, or tolerance is not a number",
		"gemm": "if the shapes do not match, or an argument is of the wrong type",
		"elemMultiplyBy": "if x is not a number, Matrix, or list whose shape matches or broadcasts to this matrix",
		"elemDivideBy": "if x is not a number, Matrix, or list whose shape matches or broadcasts to this matrix",
		"pow": "if k is not a number, Matrix, or list whose shape matches or broadcasts to this matrix",
		"greaterThan": "if x is not a number, Matrix, or list whose shape matches or broadcasts to this matrix",
		"round": "if places is not a number",
		"clamp": "if lo or hi is not a number or null, or lo is greater than hi",
		"fill": "if value is not a number",
		"randomize": "if mean or sd is not a number, or sd is negative",
		"apply": "if func is not a function, or it returns something other than a number, or resizes the matrix",
		"apply1": "if func is not a function, or it returns something other than a number, or resizes the matrix",
		"sum": "if axis is not 0, 1, or null",
		"sumOfSquares": "if axis is not 0, 1, or null",
		"max": "if axis is not 0, 1, or null, or there are no elements to reduce",
		"min": "if axis is not 0, 1, or null, or there are no elements to reduce",
		"argmax": "if axis is not 0, 1, or null, or there are no elements to reduce",
		"argmin": "if axis is not 0, 1, or null, or there are no elements to reduce",
		"softmax": "if axis is not 0, 1, or null",
		"determinant": "if the matrix is not square",
		"inverse": "if the matrix is not square, or is singular",
		"solve": "if the matrix is not square or is singular, or b is not a Matrix or list with one row per equation",
		"swapRows": "if row1 or row2 is out of range",
		"swapColumns": "if column1 or column2 is out of range",
		"rowCross": "if either operand does not have 3 columns, or m2 does not have one row, or as many as this matrix",
		"convolve": "if kernel is not a Matrix or list, is empty, or is larger than the matrix, or out is not a Matrix or null",
		"softmaxCrossEntropy": "if targets does not match this matrix or has a class index out of range, or outProbs is not a separate Matrix or null",
		"toRawData": "if rd is not a RawData or can't hold the result, startPos is negative, or dtype is unknown",
		"readRawData": "if rd is not a RawData, startPos is negative, dtype is unknown, or there is not enough valid data",
		"format": "if fieldWidth is negative or not a number, or precision is not null or a number from 0 to 15",
		"size=": "if the value is not a list of two numbers, either is negative, or the matrix would be too large",
		"rows=": "if the value is negative or not a number, or the matrix would be too large",
		"columns=": "if the value is negative or not a number, or the matrix would be too large" },
	"physicsCore": {
		"updateGeometry": "if an argument is not a Matrix of the right shape, or a shape refers to a body or vertex that does not exist",
		"findPairs": "if an argument is not a Matrix of the right shape",
		"solveContacts": "if an argument is not a Matrix of the right shape, dt is not positive, or a contact is not valid",
		"collidePairs": "if an argument is not a Matrix of the right shape, a pair refers to a shape that does not exist, or prevContacts and contacts are the same matrix" } }

// Scan all source files.
print "Scanning C++ source files for return types..."
typeCount = 0
for heading in sectionConfig.indexes
	cfg = sectionConfig[heading]
	cppFile = cfg[2]
	moduleVar = cfg[3]
	isGlobal = cfg[4]
	types = {}
	nullable = {}
	fallible = {}
	if isGlobal then
		scanGlobalFile(cppFile, types, nullable, fallible)
	else
		scanBindingFile(cppFile, moduleVar, types, nullable, fallible)
	end if
	apiReturnType[heading] = types
	apiNullable[heading] = nullable
	apiFallible[heading] = fallible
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
// Look up when an API gives some result: the text in the conditions table (by
// section heading) if it has an entry, "on failure" if the scanner found that
// it can, or else null.
findCondition = function(apiName, found, conditions, heading)
	if conditions.hasIndex(heading) and conditions[heading].hasIndex(apiName) then
		return conditions[heading][apiName]
	end if
	if found.hasIndex(apiName) then return "on failure"
	return null
end function

generatePage = function(apiName, params, purpose, retType, errorCondition, nullCondition, pagePath)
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
	if retType == "null" and not errorCondition then
		lines.push "None."
	else
		lines.push "|Condition |Return Value|"
		lines.push "|------|------|"
		if errorCondition then lines.push "|" + errorCondition + " |error|"
		if nullCondition then lines.push "|" + nullCondition + " |null|"
		if errorCondition or nullCondition then
			lines.push "|(otherwise) |" + retType + "|"
		else
			lines.push "|(always) |" + retType + "|"
		end if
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
	if returnTypeOverrides.hasIndex(currentHeading) then
		overrides = returnTypeOverrides[currentHeading]
		if overrides.hasIndex(apiName) then retType = overrides[apiName]
	end if

	// Determine when it returns an error or null, if ever ("any" already
	// includes null, and "null" is nothing else)
	errorCondition = findCondition(apiName, apiFallible[currentHeading], errorConditions, currentHeading)
	nullCondition = null
	if retType != "any" and retType != "null" then
		nullCondition = findCondition(apiName, apiNullable[currentHeading], nullConditions, currentHeading)
	end if

	// Parse parameters
	params = parseParams(paramStr)

	// Generate and write individual page
	pageName = currentPrefix + "." + apiName + ".md"
	pagePath = file.child(file.child(wikiDir, currentFolder), pageName)
	pageContent = generatePage(apiName, params, purpose, retType, errorCondition, nullCondition, pagePath)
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
