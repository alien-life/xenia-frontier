project_root = "../../../.."
include(project_root.."/tools/build")

-- XeniaDestiny (KBM, research/kbm/PLAN_KBM.md): the mouse-and-keyboard input driver (Linux and Windows).
group("src")
project("xenia-hid-xdrkbm")
  uuid("6c5d4a7e-2f0b-4d39-9a0e-5b8e1c7d3f21")
  kind("StaticLib")
  language("C++")
  links({
    "xenia-base",
    "xenia-hid",
    "xenia-ui",
  })
  defines({
  })
  local_platform_files()
