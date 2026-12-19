# anope-nickserv-restore
Anope module that keeps users identified across an InspIRCd restart. After a restart, NickServ's nick protection can rename users who aren't at their computer to a Guest nick. This opens a short window after services relink and automatically re-identifies users who were logged in before the restart.
