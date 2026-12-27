"""
Process and service exit codes shared by the AI adapter entry points.

The one-shot adapter and the resident instruction service report the same
outcomes with the same numbers, so a script can treat them interchangeably.
"""

EXIT_OK = 0
EXIT_REJECTED = 2
EXIT_FAILED = 4
EXIT_ACCEPTANCE_CANCELED = 5
EXIT_ACCEPTANCE_UNCONFIRMED = 6
EXIT_REFUSED = 7
EXIT_CLARIFICATION = 8
