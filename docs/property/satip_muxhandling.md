:

Option                  | Description
------------------------|------------------------------------------
**Auto**                | When the network has no mux that matches the request, create one for the session and remove it again when the session ends. A mux that exists is used as it is.
**Keep**                | As Auto, but a mux created for a session stays when it has services.
**Reject**              | Always reject.
**Reject exact match**  | Always reject but allow partial match.  
