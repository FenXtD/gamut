# Working together in Gamut Studio

Several people can edit the same scene at the same time. Everyone sees everyone else's changes
as they happen. There is no server to install and nothing to configure.

## Start

1. Everyone opens the same project. The usual way is a Git clone of the same repository.
2. One person opens the scene and clicks **Share** in the toolbar, then **Share this scene**.
   Studio copies an invite that looks like `gamut://collab/192.168.1.20:27970/...` to the
   clipboard. Send it to your teammates in any chat app.
3. Each teammate clicks **Share**, pastes the invite into **Join a teammate** and clicks
   **Join**. Studio opens the shared scene.

That is all. From then on, every edit anyone makes reaches everyone else: moving, renaming,
adding and deleting objects, changing components, and undo and redo.

## While you work

- The **Collaboration** window (click **Share**, or the status pill beside it) lists who is in
  the session and what each person has selected. **Go to** moves your view to where someone is
  working, and **Select** selects what they have selected.
- Two people can change different components of one object at the same time, and both changes
  stay. When two people change the same component, the later change wins and the other person
  gets a notice. Editing an object that someone else has just deleted is dropped, with a
  notice.
- The host can untick **Can edit** to make someone view-only, or **Remove** them.
- If your connection drops, Studio reconnects by itself and catches up on what you missed.
  Edits you made while offline are sent once you are back.
- Save as usual. Each person saves the shared scene into their own copy of the project, and the
  scene files come out the same.

**Stop sharing** (host) or **Leave session** ends it. Everyone keeps the scene as it was.

## Across the internet

The invite works on the same local network straight away. Teammates elsewhere need one of these:

- A VPN that puts everyone on one network, such as Tailscale or ZeroTier. This is the easiest.
- UDP port 27970 forwarded to the host's computer. Studio shows the port in the Collaboration
  window. Then replace the address in the invite with the host's public address.

## Safety

Each share creates a new encryption key and password, and both travel only inside the invite.
Someone without the invite cannot join, and a joiner will not talk to any computer other than
the one that made the invite. Treat an invite like a password: anyone who has it can edit
until you stop sharing.

## Limits

The session shares the scene, not the files. New models, textures, prefabs and scripts travel
through Git as usual. See "Studio collaboration" in [KNOWN_LIMITATIONS.md](KNOWN_LIMITATIONS.md)
for the full list, and [ADR-2607](TECHNOLOGY_DECISIONS.md) for how it works.

## For engine users

`gamut::collab::Session` (in `engine/collab/include/gamut/collab/session.hpp`) offers the same
thing to your own tools: `Session::share(scene)` returns an invite, and
`Session::join(scene, invite)` joins with it.
