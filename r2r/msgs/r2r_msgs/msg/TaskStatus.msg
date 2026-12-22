uint8 PENDING=0
uint8 RUNNING=1
uint8 SUCCEEDED=2
uint8 FAILED=3
uint8 CANCELLED=4
uint8 KILLED=5
string session_id
string step_id
uint8 state           # @r2r.enum [0, 1, 2, 3, 4, 5]
string message
builtin_interfaces/Time stamp
