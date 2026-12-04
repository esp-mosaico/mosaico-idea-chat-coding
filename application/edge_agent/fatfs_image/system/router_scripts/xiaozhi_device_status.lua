local system = require("system")
local info = system.info()
if args.include_memory then
    info.memory = system.memory()
end
return info
