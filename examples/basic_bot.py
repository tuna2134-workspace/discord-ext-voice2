"""Basic discord.py bot demonstrating discord-ext-voice playback and recording.

Usage::

    DISCORD_BOT_TOKEN=... python examples/basic_bot.py

Commands:
    !join [channel]
    !play <path_or_url>
    !pause
    !resume
    !stop
    !record [mixed|users]
    !stoprecord
    !leave
"""

from __future__ import annotations

import logging
import os
from typing import Optional

import discord
from discord.ext import commands

from discord_ext_voice import (
    MixedWaveSink,
    NativeVoiceClient,
    PerUserWaveSink,
)

logging.basicConfig(level=logging.INFO)
logger = logging.getLogger("basic_bot")

intents = discord.Intents.default()
intents.guilds = True
intents.voice_states = True
intents.message_content = True

bot = commands.Bot(command_prefix="!", intents=intents)


def _get_native_voice(ctx: commands.Context) -> Optional[NativeVoiceClient]:
    voice = ctx.voice_client
    if isinstance(voice, NativeVoiceClient):
        return voice
    return None


@bot.event
async def on_ready() -> None:
    if bot.user is not None:
        logger.info("Logged in as %s (id=%s)", bot.user, bot.user.id)


@bot.command(name="join")
@commands.guild_only()
async def join(
    ctx: commands.Context,
    channel: Optional[discord.VoiceChannel] = None,
) -> None:
    """Join the command author's voice channel (or a specified one)."""
    if ctx.voice_client is not None:
        await ctx.send("Already connected to a voice channel.")
        return

    if channel is None:
        author = ctx.author
        if isinstance(author, discord.Member) and author.voice is not None:
            channel = author.voice.channel
    if channel is None:
        await ctx.send("You must be in a voice channel, or provide one.")
        return

    await channel.connect(cls=NativeVoiceClient)
    await ctx.send(f"Joined {channel.mention}.")


@bot.command(name="play")
@commands.guild_only()
async def play(ctx: commands.Context, *, path_or_url: str) -> None:
    """Play a local file path or media URL."""
    voice = _get_native_voice(ctx)
    if voice is None:
        await ctx.send("Not connected. Use !join first.")
        return

    def after(error: Optional[str]) -> None:
        if error:
            logger.error("Playback failed: %s", error)
        else:
            logger.info("Playback finished")

    if not voice.play_file(path_or_url, after=after):
        await ctx.send("Failed to start playback.")
        return

    await ctx.send(f"Playing: {path_or_url}")


@bot.command(name="pause")
@commands.guild_only()
async def pause(ctx: commands.Context) -> None:
    """Pause the current playback."""
    voice = _get_native_voice(ctx)
    if voice is None or not voice.is_playing():
        await ctx.send("Nothing is playing.")
        return
    voice.pause()
    await ctx.send("Paused.")


@bot.command(name="resume")
@commands.guild_only()
async def resume(ctx: commands.Context) -> None:
    """Resume paused playback."""
    voice = _get_native_voice(ctx)
    if voice is None or not voice.is_paused():
        await ctx.send("Nothing is paused.")
        return
    voice.resume()
    await ctx.send("Resumed.")


@bot.command(name="stop")
@commands.guild_only()
async def stop(ctx: commands.Context) -> None:
    """Stop the current playback."""
    voice = _get_native_voice(ctx)
    if voice is None:
        await ctx.send("Not connected. Use !join first.")
        return
    voice.stop()
    await ctx.send("Stopped playback.")


@bot.command(name="record")
@commands.guild_only()
async def record(ctx: commands.Context, mode: str = "users") -> None:
    """Start recording: ``!record users`` (per-user WAVs) or ``!record mixed``."""
    voice = _get_native_voice(ctx)
    if voice is None:
        await ctx.send("Not connected. Use !join first.")
        return
    if voice.is_recording():
        await ctx.send("Already recording.")
        return

    mode = mode.lower()
    if mode == "mixed":
        os.makedirs("recordings", exist_ok=True)
        sink = MixedWaveSink(os.path.join("recordings", "mixed.wav"))
        await ctx.send("Recording mixed audio to recordings/mixed.wav.")
    elif mode == "users":
        os.makedirs(os.path.join("recordings", "users"), exist_ok=True)
        sink = PerUserWaveSink(os.path.join("recordings", "users"))
        await ctx.send("Recording per-user audio to recordings/users/.")
    else:
        await ctx.send("Usage: !record [mixed|users]")
        return

    voice.start_recording(sink)


@bot.command(name="stoprecord")
@commands.guild_only()
async def stoprecord(ctx: commands.Context) -> None:
    """Stop recording and report the output files."""
    voice = _get_native_voice(ctx)
    if voice is None:
        await ctx.send("Not connected. Use !join first.")
        return
    if not voice.is_recording():
        await ctx.send("Not recording.")
        return

    files = voice.stop_recording()
    if files:
        listing = "\n".join(files)
        await ctx.send(f"Recording stopped. Files:\n{listing}")
    else:
        await ctx.send("Recording stopped. No files were produced.")


@bot.command(name="leave")
@commands.guild_only()
async def leave(ctx: commands.Context) -> None:
    """Disconnect from the voice channel."""
    voice = _get_native_voice(ctx)
    if voice is None:
        await ctx.send("Not connected.")
        return
    await voice.disconnect()
    await ctx.send("Left the voice channel.")


@bot.event
async def on_command_error(
    ctx: commands.Context, error: commands.CommandError
) -> None:
    if isinstance(error, commands.CommandNotFound):
        return
    if isinstance(error, commands.MissingRequiredArgument):
        await ctx.send(f"Missing argument: {error.param.name}")
        return
    logger.exception("Command error", exc_info=error)
    await ctx.send(f"Error: {error}")


def main() -> None:
    token = os.environ.get("DISCORD_BOT_TOKEN")
    if not token:
        raise SystemExit("Set DISCORD_BOT_TOKEN in the environment before running.")
    bot.run(token)


if __name__ == "__main__":
    main()
