#!/bin/bash
# test-promptd.sh: promptd on a private bus. Built with PROMPTD_TESTING, it takes this test as the program that shows prompts.
source "$(dirname "$0")/../../../../scripts/tests/checks.sh"
source "$root/scripts/tests/target.sh"
source "$root/scripts/tests/bus.sh"
compile promptd "gio-2.0 libxml-2.0 libselinux" -DPROMPTD_TESTING "$root/userspace/daemons/promptd/main.c" "$identity" "$xml"
service=org.openwave.Prompt path=/org/openwave/Prompt interface=org.openwave.Prompt1
daemon=
trap 'stop; stop_bus; rm -rf "$work"' EXIT
start_bus
start_client
connect watcher > /dev/null

stop() { stop_program $daemon; }
start()
{
    DBUS_SESSION_BUS_ADDRESS=$bus_address ./promptd "$(readlink /proc/$bus_client/exe)" "$work/renderer.pid" 2>> errors.log &
    daemon=$!
    until_true owned watcher $service > /dev/null || { cat errors.log; exit 1; }
}
# begin: a new service, somebody who shows its prompts and somebody who asks
begin()
{
    stop
    echo "$bus_client" > renderer.pid
    start
    connect renderer > /dev/null
    connect client > /dev/null
    call renderer RegisterRenderer > /dev/null
}

plain="'title': <'Replace file?'>, 'message': <'Keep original on cancel.'>"
created() { "$@" && prompt=${reply#"('"} && prompt=${prompt%"',)"}; } # COMMAND...: the new prompt is $prompt
ask_for() { created call "${by:-client}" Request '(sa{sv})' "('$1', {$2})"; } # KIND OPTIONS
request() { ask_for "${2:-confirmation}" "$plain${1:+, $1}"; }                  # [MORE-OPTIONS [KIND]]
refused() { ! ask_for "$@" && [[ $reply == *org.openwave.Prompt.Error.InvalidRequest* ]]; }
wrong() { refused "${2:-confirmation}" "$plain${1:+, $1}"; }
# shown PROMPT KIND PART...: this prompt is the next one, and has these options
shown()
{
    local part
    call renderer Next && [[ $reply == "('$1', '$2', "* ]] || return 1
    for part in "${@:3}"; do
        [[ $reply == *"$part"* ]] || { echo "without $part"; return 1; }
    done
}
idle() { call renderer Next && [[ $reply == "('', "* ]]; }
respond() { call renderer Respond '(sss)' "('$1', '$2', \"${3:-}\")"; }
too_bad() { denied "Error.${by:-InvalidResponse}" renderer Respond '(sss)' "('$1', '$2', \"${3:-}\")"; }
quoted() { [[ $1 == *"'"* ]] && echo "\"$1\"" || echo "'$1'"; }
result() { answers "(true, '$2', $(quoted "${3:-}"))" "${by:-client}" GetResult '(s)' "('$1',)"; } # PROMPT OUTCOME [TEXT]
waiting() { answers "(false, '', '')" client GetResult '(s)' "('$1',)"; }
acknowledge() { call client Acknowledge '(s)' "('$1',)"; }
error() { denied "org.openwave.Prompt.Error.$1" "${@:2}"; } # NAME CONNECTION METHOD...

# A password
secret="'title': <'Network'>, 'secret': <true>, 'allowPasswordReveal': <true>, 'minLength': <uint32 8>"
begin
check "asking for a password" ask_for text_input "$secret"
check "shows it" shown "$prompt" text_input "'secret': <true>" "'allowPasswordReveal': <true>"
check "the answer" respond "$prompt" accepted test-password
check "arrives" result "$prompt" accepted test-password
connect other > /dev/null
check "but only at whoever asked" error Unauthorized other GetResult '(s)' "('$prompt',)"
check "a password in a question" refused confirmation "$secret"
check "secret as a text" refused text_input "'title': <'Network'>, 'secret': <'true'>, 'allowPasswordReveal': <true>, 'minLength': <uint32 8>"
check "reveal as a number" refused text_input "'title': <'Network'>, 'secret': <true>, 'allowPasswordReveal': <uint32 1>, 'minLength': <uint32 8>"
check "reveal without secret" refused text_input "'title': <'Network'>, 'secret': <false>, 'allowPasswordReveal': <true>, 'minLength': <uint32 8>"

# One after the other
begin
check "a first prompt" request; first=$prompt
check "a second one" request; second=$prompt
check "has another name" not same "$first" "$second"
check "the first one is shown" shown "$first" confirmation
check "and stays" shown "$first" confirmation
check "the second one can't be answered yet" too_bad "$second" accepted
check "the first one can" respond "$first" accepted
check "then comes the second" shown "$second" confirmation
check "the result" result "$first" accepted
check "stays" result "$first" accepted
check "until it is acknowledged" acknowledge "$first"
check "and is gone then" error UnknownRequest client GetResult '(s)' "('$first',)"

# Who may do what
begin
connect outsider > /dev/null
check "a prompt" request
for method in Cancel GetResult Acknowledge; do
    check "others: $method" error Unauthorized outsider $method '(s)' "('$prompt',)"
done
check "others: Next" error Unauthorized outsider Next
check "others: Respond" error Unauthorized outsider Respond '(sss)' "('$prompt', 'accepted', '')"
check "others: RegisterRenderer" error Busy outsider RegisterRenderer
check "nothing happened" waiting "$prompt"

begin
check "one program asks" request; first=$prompt
by=outsider check "another one too" request; second=$prompt
check "the first comes first" shown "$first" confirmation
check "its answer" respond "$first" accepted
check "then the second" shown "$second" confirmation
check "the second can't see the first's" error Unauthorized outsider GetResult '(s)' "('$first',)"
check "but the first can" result "$first" accepted
check "the second's answer" respond "$second" cancelled
by=outsider check "arrives there" result "$second" cancelled

begin
check "whose prompt it is" request
check "comes from the connection" shown "$prompt" confirmation "'ownerPid': <uint32 $bus_client>"
for_application() { call client RequestForApplication '(ssa{sv})' "('$1', 'confirmation', {$plain})"; }
respond "$prompt" accepted > /dev/null
check "a prompt for an application" created for_application org.example.player
check "names it" shown "$prompt" confirmation "'applicationId': <'org.example.player'>" "'ownerPid': <uint32 0>"
check "with a name that isn't one" error Unauthorized client RequestForApplication '(ssa{sv})' "('not an id', 'confirmation', {$plain})"

begin
echo 1 > renderer.pid
check "another process can't show prompts" error Unauthorized outsider RegisterRenderer

# Progress
update() { call client Update '(sds)' "('$prompt', $1, '$2')"; }
begin
check "progress" ask_for progress \
    "'title': <'Installing Gapless'>, 'message': <'Version 4.6.2'>, 'acceptLabel': <'Hide'>, 'timeoutMs': <uint32 1800000>"
check "is unknown first" shown "$prompt" progress "'progress': <-1.0>" "'status': <''>"
check "then changes" update 0.64 "Installing files"
check "and is shown" shown "$prompt" progress "'progress': <0.64000000000000001>" "'status': <'Installing files'>"
check "not by others" error Unauthorized renderer Update '(sds)' "('$prompt', 0.9, 'forged')"
long=$(printf 'x%.0s' {1..201})
for values in "1.5, 'too far'" "-0.5, 'negative'" "0.5, 'line\\nbreak'" "0.5, '$long'"; do
    check "${values:0:30}" error InvalidRequest client Update '(sds)' "('$prompt', $values)"
done
check "hiding it" respond "$prompt" accepted
check "ends the changes" error InvalidRequest client Update '(sds)' "('$prompt', 0.8, 'after hide')"
check "it can be acknowledged" acknowledge "$prompt"
check "a question" request
check "has no progress" error InvalidRequest client Update '(sds)' "('$prompt', 0.5, 'nope')"

# Bad requests
begin
check "an unknown kind" wrong "" password
check "an application that gives its name" wrong "'applicationId': <'settings'>"
check "or its process" wrong "'ownerPid': <uint32 1>"
check "a long title" refused confirmation "'title': <'$(printf 'x%.0s' {1..161})'>, 'message': <'Message'>"
check "no time" wrong "'timeoutMs': <uint32 0>"
check "a long answer" wrong "'maxLength': <uint32 513>" text_input
check "a broken pattern" wrong "'validationPattern': <'['>" text_input
check "a minimum above the maximum" wrong "'minLength': <uint32 10>, 'maxLength': <uint32 3>" text_input
check "a text in a message" wrong "'initialText': <'secret'>" message
check "none of them is shown" idle

check "a text with a pattern" request "'validationPattern': <'[A-Z]{2,4}'>, 'minLength': <uint32 2>, 'maxLength': <uint32 4>" text_input
check "and a length" shown "$prompt" text_input "'minLength': <uint32 2>" "'maxLength': <uint32 4>"
for value in a ABCDE ab 'AB\n'; do
    check "not $value" too_bad "$prompt" accepted "$value"
done
check "but ABC" respond "$prompt" accepted ABC
check "arrives" result "$prompt" accepted ABC

# Forms
network="'ssid': <{'minLength': <uint32 1>, 'maxLength': <uint32 32>, 'maxBytes': <uint32 32>}>, \
'security': <{'initialText': <'wpa'>, 'choices': <{'wpa': <'WPA Personal'>, 'open': <'Open'>}>}>, \
'password': <{'secret': <true>, 'minLength': <uint32 8>, 'maxLength': <uint32 63>, 'activeWhenField': <'security'>, 'activeWhenValue': <'wpa'>}>"
form() # [ORDER [FIELDS]]
{
    echo "'title': <'Add Network'>, 'fieldOrder': <'${1:-ssid,security,password}'>, 'fields': <@a{sv} {${2-$network}}>"
}
begin
check "a form" ask_for form "$(form)"
check "is shown" shown "$prompt" form
while read -r values; do
    check "not $values" too_bad "$prompt" accepted "$values"
done <<END
{'ssid': 'Network', 'security': 'wpa', 'password': 'short'}
{'ssid': '$(printf 'あ%.0s' {1..11})', 'security': 'wpa', 'password': 'password'}
{'ssid': 'Network', 'security': 'unknown', 'password': 'password'}
{'ssid': 'Network', 'security': 'open', 'password': 'password'}
{'ssid': 'Network', 'security': 'wpa'}
{'ssid': 'Network', 'security': 'wpa', 'password': 'password', 'extra': 'x'}
not a dictionary
{'ssid': 'x', 'ssid': 'y', 'security': 'open'}
END
valid="{'ssid': 'Network', 'security': 'wpa', 'password': 'password'}"
connect outsider > /dev/null
check "not from others" error Unauthorized outsider Respond '(sss)' "('$prompt', 'accepted', \"$valid\")"
check "a good answer" respond "$prompt" accepted "$valid"
check "arrives" result "$prompt" accepted "$valid"
check "only at whoever asked" error Unauthorized outsider GetResult '(s)' "('$prompt',)"
acknowledge "$prompt" > /dev/null
open="{'ssid': 'Open network', 'security': 'open', 'password': ''}"
check "a network without a password" ask_for form "$(form)"
check "is the next form" shown "$prompt" form
check "has a good answer, too" respond "$prompt" accepted "$open"
check "that arrives" result "$prompt" accepted "$open"
acknowledge "$prompt" > /dev/null
check "a form that is cancelled" ask_for form "$(form)"
check "is shown as well" shown "$prompt" form
check "has no answer" too_bad "$prompt" cancelled "$valid"
check "cancelling it" call client Cancel '(s)' "('$prompt',)"
check "is the result" result "$prompt" cancelled

when() { echo "'activeWhenField': <'$1'>, 'activeWhenValue': <'manual'>"; }
addresses="'ipMode': <{'label': <'IP configuration'>, 'initialText': <'manual'>, 'choices': <{'automatic': <'Automatic (DHCP)'>, 'manual': <'Manual'>}>}>, \
'address': <{'label': <'IPv4 address'>, 'initialText': <'192.168.1.50'>, 'minLength': <uint32 1>, 'maxLength': <uint32 15>, $(when ipMode)}>, \
'prefix': <{'label': <'Subnet prefix (0–32)'>, 'initialText': <'24'>, 'minLength': <uint32 1>, 'maxLength': <uint32 2>, $(when ipMode)}>, \
'gateway': <{'label': <'Gateway (optional)'>, 'initialText': <''>, 'maxLength': <uint32 15>, $(when ipMode)}>, \
'dnsMode': <{'label': <'DNS configuration'>, 'initialText': <'manual'>, 'choices': <{'automatic': <'Automatic'>, 'manual': <'Manual'>}>}>, \
'dnsServers': <{'label': <'DNS servers'>, 'initialText': <'1.1.1.1, 2001:4860:4860::8888'>, 'minLength': <uint32 1>, 'maxLength': <uint32 512>, $(when dnsMode)}>"
for values in "{'ipMode': 'manual', 'address': '192.168.1.50', 'prefix': '24', 'gateway': '', 'dnsMode': 'manual', 'dnsServers': '1.1.1.1, 2001:4860:4860::8888'}" \
    "{'ipMode': 'automatic', 'address': '', 'prefix': '', 'gateway': '', 'dnsMode': 'automatic', 'dnsServers': ''}"; do
    check "a form with six fields" ask_for form "$(form ipMode,address,prefix,gateway,dnsMode,dnsServers "$addresses")"
    check "is shown" shown "$prompt" form
    check "answered with $values" respond "$prompt" accepted "$values"
    check "and gives that" result "$prompt" accepted "$values"
    acknowledge "$prompt" > /dev/null
done

begin
field() { refused form "$(form "${2:-ssid,security,password}" "'ssid': <{$1}>")"; }
check "a field twice" refused form "$(form ssid,ssid,security)"
check "a field that isn't there" refused form "$(form unknown)"
check "no fields" refused form "$(form "" "")"
check "secret as a text in a field" field "'secret': <'true'>"
check "a first value that isn't a choice" field "'choices': <{'open': <'Open'>}>, 'initialText': <'unknown'>" ssid
check "a condition on a field that isn't there" field "'activeWhenField': <'missing'>, 'activeWhenValue': <'open'>" ssid
check "no bytes" field "'maxBytes': <uint32 0>" ssid
check "an unknown option" field "'unknownOption': <'x'>" ssid
check "none of them is shown" idle

# Several text boxes
vault="'name': <{'placeholder': <'Name'>, 'minLength': <uint32 1>, 'maxLength': <uint32 40>}>, \
'password': <{'placeholder': <'Password'>, 'secret': <true>, 'optional': <true>, 'minLength': <uint32 6>, 'maxLength': <uint32 64>}>, \
'again': <{'placeholder': <'The password again'>, 'secret': <true>, 'matches': <'password'>}>"
boxes() # [ORDER [FIELDS [MORE-OPTIONS]]]
{
    echo "'title': <'New vault'>, 'fieldOrder': <'${1-name,password,again}'>, 'fields': <@a{sv} {${2-$vault}}>${3:+, $3}"
}
begin
check "several text boxes" ask_for multi_text_input "$(boxes name,password,again "$vault" "'allowPasswordReveal': <true>")"
check "are shown" shown "$prompt" multi_text_input "'matches': <'password'>" "'allowPasswordReveal': <true>"
while read -r values; do
    check "not $values" too_bad "$prompt" accepted "$values"
done <<'END'
{'name': '', 'password': 'secret-1', 'again': 'secret-1'}
{'name': 'Diary', 'password': 'short', 'again': 'short'}
{'name': 'Diary', 'password': 'secret-1', 'again': 'secret-2'}
{'name': 'Diary', 'password': 'secret-1', 'again': ''}
{'name': 'Diary', 'password': '', 'again': 'secret-1'}
{'name': 'Diary', 'password': 'secret-1'}
END
chosen="{'name': 'Diary', 'password': 'secret-1', 'again': 'secret-1'}"
check "a good answer" respond "$prompt" accepted "$chosen"
check "arrives" result "$prompt" accepted "$chosen"
acknowledge "$prompt" > /dev/null
check "without a password" ask_for multi_text_input "$(boxes)"
check "they are shown" shown "$prompt" multi_text_input
check "and both may be empty" respond "$prompt" accepted "{'name': 'Diary', 'password': '', 'again': ''}"
acknowledge "$prompt" > /dev/null

begin
few() { error TooFewTextBoxes client Request '(sa{sv})' "('multi_text_input', {$(boxes "$@")})"; }
check "a single text box" few name "'name': <{'placeholder': <'Name'>}>"
check "gets the name of the right prompt" says "Use text_input for a single text box" printf %s "$reply"
check "no text boxes" few "" ""
check "not even the option" error TooFewTextBoxes client Request '(sa{sv})' "('multi_text_input', {'title': <'New vault'>})"
order() { seq -s, -f 'box%g' "$1"; }
many() { seq -s', ' -f "'box%g': <{'label': <'Box'>}>" "$1"; }
check "two are enough" ask_for multi_text_input "$(boxes "$(order 2)" "$(many 2)")"
check "six as well" ask_for multi_text_input "$(boxes "$(order 6)" "$(many 6)")"
check "but not seven" refused multi_text_input "$(boxes "$(order 7)" "$(many 7)")"
pair() { refused multi_text_input "$(boxes one,two "'one': <@a{sv} {$1}>, 'two': <@a{sv} {$2}>" "${3:-}")"; }
check "no dropdowns" pair "'choices': <{'open': <'Open'>}>, 'initialText': <'open'>" ""
check "no conditions" pair "'activeWhenField': <'two'>, 'activeWhenValue': <'x'>" ""
check "not like itself" pair "'matches': <'one'>" ""
check "not like one that isn't there" pair "'matches': <'three'>" ""
check "not like each other" pair "'matches': <'two'>" "'matches': <'one'>"
check "optional as a text" pair "'optional': <'true'>" ""
check "nothing to reveal" pair "" "" "'allowPasswordReveal': <true>"
check "no empty boxes in a form" refused form "$(form ssid "'ssid': <{'optional': <true>}>")"
check "no repeated ones either" refused form "$(form ssid,password "'ssid': <@a{sv} {}>, 'password': <{'matches': <'ssid'>}>")"

# Choices
begin
cities() { for ((i = 0; i < $1; i++)); do printf "'Region/City_%s': <'Region/City %s'>, " $i $i; done | sed 's/, $//'; }
check "600 choices" ask_for selection \
    "'title': <'Time zone'>, 'choices': <{$(cities 600)}>, 'initialText': <'Region/City_599'>, 'placeholder': <'Search city or region'>"
check "are shown" shown "$prompt" selection
check "all of them" same "$(grep -o "'Region/City_[0-9]*': <" <<< "$reply" | wc -l)" 600
for value in '' Unknown/Zone 'Region/City_1\n'; do
    check "not $value" too_bad "$prompt" accepted "$value"
done
check "no choice when cancelled" too_bad "$prompt" cancelled Region/City_1
check "one of them" respond "$prompt" accepted Region/City_42
check "arrives" result "$prompt" accepted Region/City_42

begin
choices="'choices': <{'granted': <'Allow'>, 'denied': <'Deny'>, 'not-determined': <'Ask next time'>, 'restricted': <'Restricted'>}>"
check "a choice for a permission" ask_for selection "'title': <'Save files'>, \
'message': <'Choose how this application may use the file chooser.'>, $choices, 'initialText': <'granted'>, 'acceptLabel': <'Apply'>, 'cancelLabel': <'Cancel'>"
check "is shown" shown "$prompt" selection "$choices" "'acceptLabel': <'Apply'>" "'cancelLabel': <'Cancel'>"
check "the choice" respond "$prompt" accepted denied
check "arrives" result "$prompt" accepted denied
check "the question after it" request "'acceptLabel': <'Change'>, 'cancelLabel': <'Cancel'>"
check "is shown" shown "$prompt" confirmation "'acceptLabel': <'Change'>"
check "and cancelled" respond "$prompt" cancelled
check "as it should" result "$prompt" cancelled
select_from() { refused selection "'title': <'Time zone'>, 'choices': <@a{sv} {$1}>, 'initialText': <'${2:-}'>"; }
check "no choices" select_from ""
check "a first one that isn't there" select_from "'UTC': <'UTC'>" Unknown/Zone
check "one without a name" select_from "'': <'Empty key'>"
check "one with two lines" select_from "'bad\\nkey': <'UTC'>"
check "a number" select_from "'UTC': <uint32 1>"
check "too many" select_from "$(cities 1025)"
check "none of them is shown" idle

# A delay before accepting
begin
check "a question with a delay" request "'acceptDelayMs': <uint32 700>"
check "says so" shown "$prompt" confirmation "'acceptDelayMs': <uint32 700>"
by=TooEarly check "accepting at once" too_bad "$prompt" accepted
check "does nothing" waiting "$prompt"
sleep 0.8
check "later it" respond "$prompt" accepted
check "works" result "$prompt" accepted
check "a longer delay" request "'acceptDelayMs': <uint32 5000>"
check "is shown" shown "$prompt" confirmation
check "doesn't matter for cancelling" respond "$prompt" cancelled
check "which works" result "$prompt" cancelled
check "a delay that is too long" wrong "'acceptDelayMs': <uint32 10001>"
check "one in a message" wrong "'acceptDelayMs': <uint32 1000>" message
check "one in a text" wrong "'acceptDelayMs': <uint32 1000>" text_input
check "one as a text" wrong "'acceptDelayMs': <'3000'>"
check "no delay" request "'acceptDelayMs': <uint32 0>"
check "is shown, too" shown "$prompt" confirmation
check "accepts at once" respond "$prompt" accepted

# Ends without an answer
begin
check "a prompt" request
call client Cancel '(s)' "('$prompt',)" > /dev/null
check "that is cancelled can't be answered" too_bad "$prompt" accepted
check "and says so" result "$prompt" cancelled
check "a short one" request "'timeoutMs': <uint32 1000>"
sleep 1.4
check "ends by itself" result "$prompt" timed_out
check "one whose program" request
disconnect client > /dev/null
check "has gone isn't shown" until_true idle

begin
check "two prompts" request; first=$prompt
check "one of them shown" request; second=$prompt
disconnect renderer > /dev/null
sleep 0.1
for prompt in "$first" "$second"; do
    check "end with whoever shows them" result "$prompt" renderer_lost
done
connect renderer > /dev/null
check "the next one" call renderer RegisterRenderer
check "has nothing to do" idle
check "until a prompt comes" request
check "that is shown" shown "$prompt" confirmation

begin
check "before a restart" request; first=$prompt
stop; start
check "the prompts must be shown again" call renderer RegisterRenderer
check "there is nothing" idle
check "the old one is unknown" error UnknownRequest client GetResult '(s)' "('$first',)"
check "a new one" request
check "has another name" not same "$prompt" "$first"

# Limits
begin
for turn in 1 2 3 4; do
    check "prompt $turn" request
done
check "a fifth is too much" not request
check "for now" same "${reply%%:*}" org.openwave.Prompt.Error.Busy
begin
for turn in {1..12}; do
    request > /dev/null
    call client Cancel '(s)' "('$prompt',)" > /dev/null
    acknowledge "$prompt" > /dev/null
done
check "twelve in a row are enough" not request
check "for now" same "${reply%%:*}" org.openwave.Prompt.Error.Busy
check "nothing bad was logged" lacks errors.log CRITICAL
finish
