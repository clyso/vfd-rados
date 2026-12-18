# Security

Please report security problems privately, through GitHub's
"Report a vulnerability" button on the Security tab of this repository, not
in a public issue. We aim to reply within a week.

Worth knowing when you assess an issue: the driver acts with the Ceph
credentials of the process that loads it, and any client that may write a
pool may change or delete every file in it (the cluster-wide lock is
advisory). Use pools, namespaces and Ceph client capabilities to separate
users who must not touch each other's data.
