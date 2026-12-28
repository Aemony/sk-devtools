// Changes Special K's own code, through sk-live.exe (live/live.cpp).

static json tool_live (const json& a)
{
  const string action = a.at ("action"), file = a.value ("file", "");
  const bool   build  = action == "check" || action == "patch", change = action == "patch" || action == "undo" || action == "redo";

  if (! build && ! change && action != "status") throw Error { "action must be check, patch, undo, redo or status" };
  if (build && file.empty ())                    throw Error { action + " needs file" };

  // It becomes part of a command line
  const auto type = [&](const char* extension) { return matches ((string ("*") + extension).c_str (), file.c_str ()); };
  if (! file.empty () && (file.find ('"') != string::npos || ! (type (".cpp") || (build && (type (".h") || type (".hpp") || type (".inl"))))))
    throw Error { build ? "file must be a .cpp file or header of Special K" : "file must be a .cpp file of Special K" };
  if (build && (file.size () < 3 || (file [1] != ':' && file.substr (0, 2) != "\\\\")))
    throw Error { "file must be a full path" };

  if (change) require (FULL, "Changing Special K's code");

  wstring line = wide (action);
  if (! file.empty () && action != "status")              line += L" \"" + wide (file) + L"\"";
  else if (action == "undo" && a.value ("all", false))    line += L" all";
  if (build && a.value ("new_state", false))              line += L" --new-state";
  if (action == "check" && is_32bit ())                   line += L" --32";
  if (change)                                             line += L" --pid " + std::to_wstring (g_game.pid);

  DWORD        code = 0;
  const string text = run_tool (L"sk-live.exe", line, &code);
  if (code) throw Error { text };

  return { { "output", text } };
}
